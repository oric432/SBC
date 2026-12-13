DO $backfill$
DECLARE
    missing_users integer[];
    pattern_users integer[];
    colliding_uris integer[];
BEGIN
    IF to_regclass('public.route_rules_legacy') IS NULL THEN
        RETURN;
    END IF;

    -- Keep the preflight and both inserts on the same snapshot of the legacy rows.
    CREATE TEMP TABLE legacy_route_backfill ON COMMIT DROP AS
    SELECT
        id AS legacy_id,
        'legacy-' || id AS rule_id,
        table_id,
        priority,
        uri,
        CASE
            WHEN uri = '*' THEN '_.'
            -- PJSIP can normalize escaped users and includes passwords in the printed userinfo.
            ELSE substring(uri COLLATE "C" FROM $sip$(?ix)
                ^sips?:
                ([a-z0-9_.!~*'()&=+$,;?/-]+)
                @ (?:[a-z0-9.-]+|\[[0-9a-f:.]+\]) (?::[0-9]+)?
                (?:[;?][^[:space:]@<>]*)? $
            $sip$)
        END AS dest_pattern,
        sip_address,
        port,
        codec
    FROM public.route_rules_legacy;

    SELECT
        array_agg(legacy_id ORDER BY legacy_id) FILTER (WHERE dest_pattern IS NULL),
        array_agg(legacy_id ORDER BY legacy_id) FILTER (WHERE uri <> '*' AND left(dest_pattern, 1) = '_')
    INTO missing_users, pattern_users
    FROM pg_temp.legacy_route_backfill;

    SELECT array_agg(routes.legacy_id ORDER BY routes.legacy_id)
    INTO colliding_uris
    FROM pg_temp.legacy_route_backfill AS routes
    JOIN (
        SELECT table_id, dest_pattern
        FROM pg_temp.legacy_route_backfill
        WHERE uri <> '*' AND dest_pattern IS NOT NULL
        GROUP BY table_id, dest_pattern
        HAVING count(DISTINCT uri COLLATE "C") > 1
    ) AS collisions USING (table_id, dest_pattern)
    WHERE routes.uri <> '*';

    IF missing_users IS NOT NULL OR pattern_users IS NOT NULL OR colliding_uris IS NOT NULL THEN
        RAISE EXCEPTION 'Migration 0001 cannot backfill legacy route row IDs. %', concat_ws('; ',
            'no extractable SIP user: ' || missing_users::text,
            'SIP user starts with _: ' || pattern_users::text,
            'distinct same-table URIs share a SIP user: ' || colliding_uris::text
        );
    END IF;

    INSERT INTO public.route_rules (id, table_id, priority, action, dest_pattern, source_cidr)
    SELECT rule_id, table_id, priority, 'route', dest_pattern, ARRAY[]::text[]
    FROM pg_temp.legacy_route_backfill;

    INSERT INTO public.route_targets (rule_id, target_index, kind, address, port, codec)
    SELECT rule_id, 0, 'sip', sip_address, port, codec
    FROM pg_temp.legacy_route_backfill;

    UPDATE public.route_tables AS tables
    SET version = tables.version + 1
    WHERE EXISTS (
        SELECT 1
        FROM pg_temp.legacy_route_backfill AS routes
        WHERE routes.table_id = tables.table_id
    );
END;
$backfill$;
