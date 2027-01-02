from __future__ import annotations

import hashlib
import json
import logging
import re
import select
import socket
import struct
import threading
import time
import urllib.parse
import uuid
from collections import Counter
from contextlib import ExitStack, closing
from dataclasses import dataclass
from pathlib import Path

import pytest

from ..conftest import RouteRule, RouteTarget, SipUserFixture
from .conftest import PCAP_PATHS, _backend_call, fetch_control_plane_calls, start_sipp, stop_sipp
from .scenarios import SCENARIOS

_log = logging.getLogger("integration.b2bua")

_INGRESS_VALIDATION_SETTINGS = {"logging": {"level": "trace", "pjsip_level": "2"}}
_HOLD_TIMEOUT_SETTINGS = {"sip": {"max_hold_duration_s": 5}, "logging": {"level": "trace"}}
_ISOLATION_SETTINGS = {
    "sip.source_rate_limit": {"retry_after_s": 7, "exempt_cidrs": []},
    "sip.source_rate_limit.invite": {"burst_capacity": 1, "hard_burst_capacity": 2, "requests_per_second": 0.0},
    "sip.source_rate_limit.registration": {"burst_capacity": 2, "hard_burst_capacity": 3, "requests_per_second": 0.0},
}
_RETRANSMISSION_SETTINGS = {
    **_ISOLATION_SETTINGS,
    "sip.source_rate_limit.invite": {"burst_capacity": 2, "hard_burst_capacity": 2, "requests_per_second": 0.0},
}
# The termination event precedes removal; trace logs also prove cleanup and destruction.
_HOLD_TIMEOUT_LOG_MESSAGES = {
    "timeout": "ending call because the hold timeout expired",
    "cleanup": "dialog cleanup complete",
    "destroyed": "CallSession destroyed, releasing pool",
}


def _assert_replaces_translated_to_callee_dialog(message_trace: str) -> None:
    invite = re.search(r"INVITE sip:.*? SIP/2\.0(?P<headers>.*?)(?:\r?\n){2}", message_trace, re.DOTALL)
    invite_ok = re.search(r"SIP/2\.0 200 OK(?P<headers>.*?)(?:\r?\n){2}", message_trace, re.DOTALL)
    refer = re.search(r"REFER sip:.*? SIP/2\.0(?P<headers>.*?)(?:\r?\n){2}", message_trace, re.DOTALL)
    assert invite is not None and invite_ok is not None and refer is not None

    call_id = re.search(r"^Call-ID:\s*(\S+)", invite["headers"], re.MULTILINE)
    from_tag = re.search(r"^From:.*?;tag=([^;\s>]+)", invite["headers"], re.MULTILINE)
    to_tag = re.search(r"^To:.*?;tag=([^;\s>]+)", invite_ok["headers"], re.MULTILINE)
    replaces = re.search(r"^Refer-To:.*?[?&]Replaces=([^>\s&]+)", refer["headers"], re.MULTILINE)
    assert call_id is not None and from_tag is not None and to_tag is not None and replaces is not None

    translated = re.fullmatch(
        r"([^;]+);to-tag=([^;]+);from-tag=([^;]+)", urllib.parse.unquote(replaces.group(1))
    )
    assert translated is not None
    assert translated.groups() == (call_id.group(1), to_tag.group(1), from_tag.group(1))


def _make_rtp_probe_pcap(source: Path, destination: Path, ssrc: int) -> None:
    """Make a four-packet, uniquely tagged probe from the checked-in capture."""
    data = source.read_bytes()
    if data[:4] == b"\xd4\xc3\xb2\xa1":
        endian = "<"
    elif data[:4] == b"\xa1\xb2\xc3\xd4":
        endian = ">"
    else:
        raise ValueError(f"unsupported PCAP byte order in {source}")

    link_type = struct.unpack_from(f"{endian}I", data, 20)[0]
    if link_type != 1:
        raise ValueError(f"expected an Ethernet PCAP, got link type {link_type}")

    output = bytearray(data[:24])
    offset = 24
    rtp_offset = 14 + 20 + 8  # Ethernet + IPv4 + UDP headers in g711a.pcap.
    for _ in range(4):
        record_header = data[offset : offset + 16]
        if len(record_header) != 16:
            raise ValueError(f"expected four packets in {source}")
        _, _, packet_length, _ = struct.unpack(f"{endian}IIII", record_header)
        packet_start = offset + 16
        packet = bytearray(data[packet_start : packet_start + packet_length])
        if len(packet) != packet_length:
            raise ValueError(f"truncated packet in {source}")

        # This fixture is Ethernet/IPv4/UDP and the scenario negotiates PCMU.
        if packet[12:14] != b"\x08\x00" or packet[14] != 0x45 or packet[23] != 17:
            raise ValueError(f"unexpected packet layout in {source}")
        if packet[rtp_offset] >> 6 != 2:
            raise ValueError(f"expected RTP in {source}")

        # The fixture carries PCMA (PT 8); these probes only test packet flow.
        packet[rtp_offset + 1] &= 0x80  # Keep marker bit, set payload type to PCMU (PT 0).
        packet[rtp_offset + 8 : rtp_offset + 12] = struct.pack(">I", ssrc)
        output.extend(record_header)
        output.extend(packet)
        offset = packet_start + packet_length

    destination.write_bytes(output)


def _assert_ingress_recovery(sbc_engine, render_scenario, run_sipp_pair, log_start):
    assert sbc_engine.process is not None
    assert sbc_engine.process.poll() is None, sbc_engine.log_tail()
    assert not any("] invite: " in line for line in sbc_engine.log_lines[log_start:]), sbc_engine.log_tail()

    caller = render_scenario("caller.xml.j2", scenario_name="after_ingress_rejection", holds_ms=[])
    callee = render_scenario("callee.xml.j2", scenario_name="after_ingress_rejection", timed_probes=[])
    run_sipp_pair(caller, callee, trace=True)

    call_id = _header_value(caller.with_suffix(".messages.log").read_text(), "Call-ID")
    assert _wait_for_log(sbc_engine, f"[{call_id}] CallSession destroyed, releasing pool", log_start), sbc_engine.log_tail()
    lines = sbc_engine.log_lines[log_start:]
    assert sum("] invite: " in line for line in lines) == 1, sbc_engine.log_tail()
    assert any(f"[{call_id}] invite: " in line for line in lines), sbc_engine.log_tail()
    assert sum("CallSession destroyed, releasing pool" in line for line in lines) == 1, sbc_engine.log_tail()
    assert sbc_engine.process.poll() is None, sbc_engine.log_tail()
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize("sbc_engine", [_INGRESS_VALIDATION_SETTINGS], indirect=True, scope="function")
@pytest.mark.parametrize(
    ("method", "max_forwards", "request_uri", "missing_header", "expected_status", "log_message", "cseq"),
    [
        pytest.param(
            "OPTIONS", 70, "sip:sbc@127.0.0.1", "Max-Forwards", 400,
            "missing Max-Forwards header", "1 OPTIONS", id="missing-max-forwards",
        ),
        *[
            pytest.param(
                "OPTIONS", 70, "sip:sbc@127.0.0.1", header, None, "Missing required header(s)", "1 OPTIONS",
                id=f"missing-{header}",
            )
            for header in ("Via", "From", "To", "Call-ID", "CSeq")
        ],
        pytest.param(
            "OPTIONS", 70, "sip:sbc@[2001:::1]", None, 400, "malformed Request-URI IPv6 address", "1 OPTIONS",
            id="malformed-ipv6",
        ),
        *[
            pytest.param(
                "OPTIONS", 70, uri, None, 400, "malformed Request-URI IPv6 address", "1 OPTIONS", id=case,
            )
            for uri, case in (
                ("sip:bob@[not-an-ip]", "bracketed-hostname"),
                ("sip:bob@[1234]", "bracketed-number"),
                ("sip:bob@[192.0.2.1]", "bracketed-ipv4"),
            )
        ],
        pytest.param(
            "OPTIONS", 70, "sip:bob@999.999.999.999", None, 400, "malformed Request-URI IPv4 address", "1 OPTIONS",
            id="malformed-ipv4",
        ),
        pytest.param("OPTIONS", 70, "sip:bob@192.0.2.1:5060", None, 200, None, "1 OPTIONS", id="valid-ipv4"),
        pytest.param("OPTIONS", 70, "sip:bob@123.example.com", None, 200, None, "1 OPTIONS", id="valid-hostname"),
        pytest.param("OPTIONS", 70, "sip:[::1]:5060", None, 200, None, "1 OPTIONS", id="valid-host-only-ipv6"),
        pytest.param("OPTIONS", 70, "sip:", None, None, "Dropping ", "1 OPTIONS", id="parser-rejects-malformed-uri"),
        pytest.param(
            "OPTIONS", 70, "tel:+15550100", None, 416, "unsupported Request-URI scheme", "1 OPTIONS",
            id="unsupported-scheme",
        ),
        pytest.param("OPTIONS", 70, "sips:sbc@[2001:db8::1]", None, 200, None, "1 OPTIONS", id="supported-sips-ipv6"),
        pytest.param(
            "INVITE", 0, "sip:sbc@127.0.0.1", None, 483, "exhausted Max-Forwards", "1 INVITE", id="exhausted-invite"
        ),
        pytest.param("OPTIONS", 0, "sip:sbc@127.0.0.1", None, 200, None, "1 OPTIONS", id="exhausted-options"),
        pytest.param(
            "OPTIONS", 70, "sip:sbc@127.0.0.1", None, 400, "CSeq method mismatch", "1 REGISTER",
            id="cseq-method-mismatch",
        ),
        pytest.param(
            "OPTIONS", 70, "sip:sbc@127.0.0.1", None, None, "Dropping ", "2147483648 OPTIONS",
            id="cseq-out-of-range",
        ),
        pytest.param(
            "INVITE", 70, "sip:service@127.0.0.1", "Max-Forwards", 400,
            "missing Max-Forwards header", "1 INVITE", id="invite-missing-max-forwards",
        ),
        *[
            pytest.param(
                "INVITE", 70, "sip:service@127.0.0.1", header, None, "Missing required header(s)", "1 INVITE",
                id=f"invite-missing-{header}",
            )
            for header in ("Via", "From", "To", "Call-ID", "CSeq")
        ],
        pytest.param(
            "INVITE", 70, "sip:service@[2001:::1]", None, 400, "malformed Request-URI IPv6 address", "1 INVITE",
            id="invite-malformed-ipv6",
        ),
        pytest.param("INVITE", 70, "sip:", None, None, "Dropping ", "1 INVITE", id="invite-malformed-uri"),
        pytest.param(
            "INVITE", 70, "tel:+15550100", None, 416, "unsupported Request-URI scheme", "1 INVITE",
            id="invite-unsupported-scheme",
        ),
        pytest.param(
            "INVITE", 70, "sip:service@127.0.0.1", None, 400, "CSeq method mismatch", "1 REGISTER",
            id="invite-cseq-method-mismatch",
        ),
        pytest.param(
            "INVITE", 70, "sip:service@127.0.0.1", None, None, "Dropping ", "2147483648 INVITE",
            id="invite-cseq-out-of-range",
        ),
    ],
)
def test_b2bua_ingress_request_validation(
    sbc_engine, render_scenario, run_sipp_client, method, max_forwards,
    request_uri, missing_header, expected_status, log_message, cseq, run_sipp_pair,
):
    scenario = render_scenario(
        "ingress_validation.xml.j2",
        scenario_name="ingress_validation",
        method=method,
        max_forwards=max_forwards,
        request_uri=request_uri.replace("[", r"\x5b"),
        missing_header=missing_header,
        expected_status=expected_status,
        cseq=cseq,
    )
    log_start = len(sbc_engine.log_lines)
    trace = run_sipp_client(scenario, trace=True)
    assert trace is not None
    assert f"{method} {request_uri} SIP/2.0" in trace
    if missing_header != "CSeq":
        assert f"CSeq: {cseq}" in trace
    responses = re.findall(r"^SIP/2\.0 (\d{3})", trace, re.MULTILINE)
    assert responses == ([] if expected_status is None else [str(expected_status)]), trace
    if expected_status == 483:
        assert "SIP/2.0 483 Too Many Hops" in trace
    if log_message is not None:
        assert _wait_for_log(sbc_engine, log_message, log_start), sbc_engine.log_tail()
        _assert_ingress_recovery(sbc_engine, render_scenario, run_sipp_pair, log_start)


@pytest.mark.parametrize("sbc_engine", [_INGRESS_VALIDATION_SETTINGS], indirect=True, scope="function")
@pytest.mark.parametrize(
    ("method", "additional_header", "duplicate"),
    [
        *[
            pytest.param(method, header, duplicate, id=f"{method.lower()}-{duplicate.lower()}")
            for method in ("OPTIONS", "INVITE")
            for header, duplicate in (
                ("i: other-id", "Call-ID"),
                (f"CSeq: 2 {method}", "CSeq"),
                ("f: <sip:other@127.0.0.1>;tag=other", "From"),
                ("t: <sip:other@127.0.0.1>", "To"),
            )
        ],
        pytest.param("OPTIONS", "v: SIP/2.0/UDP 192.0.2.1;branch=z9hG4bK-proxy", None, id="repeated-via"),
    ],
)
def test_b2bua_ingress_singleton_headers(
    sbc_engine, render_scenario, run_sipp_client, method, additional_header, duplicate, run_sipp_pair,
):
    scenario = render_scenario(
        "ingress_validation.xml.j2",
        scenario_name="ingress_singleton_headers",
        method=method,
        max_forwards=70,
        request_uri="sip:sbc@127.0.0.1",
        missing_header=None,
        expected_status=None if duplicate else 200,
        additional_header=additional_header,
    )
    log_start = len(sbc_engine.log_lines)
    trace = run_sipp_client(scenario, trace=True)
    assert trace is not None
    assert additional_header in trace
    assert re.findall(r"^SIP/2\.0 (\d{3})", trace, re.MULTILINE) == ([] if duplicate else ["200"]), trace
    if duplicate:
        assert _wait_for_log(sbc_engine, f"duplicate {duplicate} header", log_start), sbc_engine.log_tail()
        _assert_ingress_recovery(sbc_engine, render_scenario, run_sipp_pair, log_start)


@pytest.mark.parametrize("sbc_engine", [_INGRESS_VALIDATION_SETTINGS], indirect=True, scope="function")
@pytest.mark.parametrize("method,extra_headers", [("OPTIONS", 58), ("INVITE", 56)])
def test_b2bua_ingress_drops_request_over_header_limit(
    sbc_engine, render_scenario, run_sipp_client, run_sipp_pair, method, extra_headers,
):
    scenario = render_scenario(
        "ingress_validation.xml.j2",
        scenario_name="ingress_header_limit",
        method=method,
        max_forwards=70,
        request_uri="sip:sbc@127.0.0.1",
        missing_header=None,
        expected_status=None,
        extra_headers=extra_headers,
    )
    log_start = len(sbc_engine.log_lines)
    trace = run_sipp_client(scenario, trace=True)
    assert trace is not None
    request = re.search(rf"^{method} sip:sbc@127\.0\.0\.1 SIP/2\.0\n(?:[^\n]+\n)+\n", trace, re.MULTILINE)
    assert request is not None, trace
    lines = request[0].splitlines()
    assert len(lines[1:-1]) == 65
    # Restore CRLFs to measure the on-wire size against PJSIP_MAX_PKT_LEN.
    assert len("\r\n".join(lines).encode("ascii")) + 2 < 4000
    assert not re.search(r"^SIP/2\.0 ", trace, re.MULTILINE), trace
    assert _wait_for_log(sbc_engine, "exceeding the 64 parsed header limit", log_start), sbc_engine.log_tail()
    _assert_ingress_recovery(sbc_engine, render_scenario, run_sipp_pair, log_start)


@pytest.mark.parametrize("sbc_engine", [_INGRESS_VALIDATION_SETTINGS], indirect=True, scope="function")
@pytest.mark.parametrize(
    "method,request_uri", [("OPTIONS", "sip:sbc@127.0.0.1"), ("INVITE", "sip:service@127.0.0.1")]
)
def test_b2bua_ingress_drops_oversized_request(
    sbc_engine, render_scenario, run_sipp_client, run_sipp_pair, method, request_uri,
):
    padding = "X-Padding: " + "a" * 1500
    scenario = render_scenario(
        "ingress_validation.xml.j2",
        scenario_name="ingress_oversized_request",
        method=method,
        max_forwards=70,
        request_uri=request_uri,
        missing_header=None,
        expected_status=None,
        additional_header=padding,
    )
    log_start = len(sbc_engine.log_lines)
    trace = run_sipp_client(scenario, trace=True)
    assert trace is not None
    assert f"{method} {request_uri} SIP/2.0" in trace
    assert padding in trace
    sent_sizes = re.findall(r"^UDP message sent \[(\d+)\] bytes:", trace, re.MULTILINE)
    assert len(sent_sizes) == 1, trace
    size = int(sent_sizes[0])
    assert 1500 < size < 4000, trace
    assert not re.search(r"^SIP/2\.0 ", trace, re.MULTILINE), trace
    assert _wait_for_log(
        sbc_engine, f"Dropping SIP request exceeding the 1500-byte limit ({size} bytes)", log_start
    ), sbc_engine.log_tail()
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()
    _assert_ingress_recovery(sbc_engine, render_scenario, run_sipp_pair, log_start)


@pytest.mark.parametrize("scenario", SCENARIOS, ids=lambda s: s.name)
def test_b2bua_call(sbc_engine, render_scenario, run_sipp_pair, scenario):
    total_hold_s = sum(scenario.holds_ms) / 1000
    _log.info("running scenario '%s' (~%.0fs call)...", scenario.name, total_hold_s)

    caller_xml = render_scenario(
        scenario.caller_template, scenario_name=scenario.name, holds_ms=scenario.holds_ms, pcap=scenario.caller_pcap
    )
    callee_xml = render_scenario(scenario.callee_template, scenario_name=scenario.name, pcap=scenario.callee_pcap)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario.name)


def test_b2bua_v2_policy_allows_call(sbc_engine, render_scenario, run_sipp_pair):
    caller_xml = render_scenario("caller.xml.j2", scenario_name="v2_policy_allowed", holds_ms=[100])
    callee_xml = render_scenario("callee.xml.j2", scenario_name="v2_policy_allowed")

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.requires_stub
def test_b2bua_v2_policy_rejects_source_cidr(sbc_engine, render_scenario, run_sipp_client):
    caller_xml = render_scenario(
        "caller.xml.j2", scenario_name="v2_policy_source_cidr_rejected", destination="blocked", expected_status=403
    )

    run_sipp_client(caller_xml)

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.requires_stub
def test_b2bua_v2_policy_selects_pattern_route(sbc_engine, render_scenario, run_sipp_pair):
    caller_xml = render_scenario(
        "caller.xml.j2", scenario_name="v2_policy_pattern_route", destination="123", holds_ms=[100]
    )
    callee_xml = render_scenario("callee.xml.j2", scenario_name="v2_policy_pattern_route")

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.requires_stub
def test_b2bua_v2_policy_rewrites_uas_request_uri(sbc_engine, ports, render_scenario, run_sipp_pair):
    caller_xml = render_scenario(
        "caller.xml.j2", scenario_name="v2_policy_rewrite_request_uri", destination="rewrite-123", holds_ms=[100]
    )
    callee_xml = render_scenario("callee.xml.j2", scenario_name="v2_policy_rewrite_request_uri")

    callee_messages = run_sipp_pair(caller_xml, callee_xml, trace_callee_messages=True)

    assert callee_messages is not None
    received_invite = re.search(r"^INVITE\s+(\S+)\s+SIP/2\.0$", callee_messages, re.MULTILINE)
    assert received_invite is not None, callee_messages
    assert received_invite.group(1) == f"sip:normalized-123@{ports.local_ip}:{ports.callee_port}"
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.requires_stub
def test_b2bua_v2_policy_routes_to_registered_user(
    sbc_engine, render_scenario, run_sipp_pair, run_sipp_register, registered_user, ports
):
    registration_xml = render_scenario(
        "register.xml.j2",
        scenario_name="v2_policy_registered_user_registration",
        username=registered_user.username,
        realm=registered_user.realm,
        password=registered_user.password,
        expires=90,
        expected_status=200,
    )
    run_sipp_register(registration_xml)
    caller_xml = render_scenario(
        "caller.xml.j2", scenario_name="v2_policy_registered_user", destination="registered", holds_ms=[100]
    )
    callee_xml = render_scenario("callee.xml.j2", scenario_name="v2_policy_registered_user")

    run_sipp_pair(caller_xml, callee_xml, callee_port=ports.register_port)

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize(
    "sbc_engine",
    [
        {
            "sip.source_rate_limit": {"exempt_cidrs": ["127.0.0.3/32"], "retry_after_s": 7},
            "sip.source_rate_limit.invite": {
                "burst_capacity": 2,
                "hard_burst_capacity": 5,
                # Keep the outcome counts independent of SIPp scheduling.
                "requests_per_second": 0.0,
            },
        }
    ],
    indirect=True,
    ids=["two-soft-five-hard"],
)
def test_b2bua_invite_ingress_throttling(sbc_engine, render_scenario, run_sipp_pair, tmp_path):
    caller = render_scenario("caller.xml.j2", scenario_name="ingress_burst", holds_ms=[], retry_after_s=7)
    callee = render_scenario("callee.xml.j2", scenario_name="ingress_burst", timed_probes=[])

    for source, expected in (
        ("127.0.0.2", {"completed": 2, "503 Retry-After 7": 3, "timeout": 3}),
        ("127.0.0.3", {"completed": 8}),
    ):
        action_log = tmp_path / f"ingress-{source}.log"
        run_sipp_pair(
            caller,
            callee,
            caller_ip=source,
            caller_calls=8,
            callee_calls=expected["completed"],
            caller_rate=20,
            caller_log=action_log,
            trace=True,
        )
        results = _ingress_outcomes(action_log)
        assert results == expected, f"unexpected SIP outcomes for {source}: {results}"
        assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def _ingress_outcomes(action_log: Path) -> Counter[str]:
    outcomes = re.findall(r"^ingress result: (.+)$", action_log.read_text(), re.MULTILINE)
    return Counter(" ".join(outcome.split()) for outcome in outcomes)


def test_b2bua_reinvite_same_sdp(sbc_engine, render_scenario, run_sipp_pair):
    """A mid-call re-INVITE carrying the same SDP is answered locally on that
    leg (200 OK) without being forwarded to the other leg."""
    scenario_name = "reinvite_same_sdp"
    caller_xml = render_scenario("reinvite_same_sdp_caller.xml.j2", scenario_name=scenario_name)
    callee_xml = render_scenario("callee.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


@pytest.mark.parametrize("ack_direction", ["sendrecv", "sendonly", "recvonly", "inactive"])
@pytest.mark.parametrize("hold_first", [False, True], ids=["active-call", "resume-after-sendonly-hold"])
@pytest.mark.parametrize("ack_zero_address", [False, True], ids=["normal-address", "zero-address"])
def test_b2bua_reinvite_offerless(
    sbc_engine, render_scenario, run_sipp_pair, ack_direction, hold_first, ack_zero_address, tmp_path
):
    """A mid-call re-INVITE with no SDP body gets an SBC-generated offer in
    the 200 OK, and the caller's ACK carries the answer."""
    scenario_name = "reinvite_offerless"
    probe_ssrc = 0xA0000010
    probe_path = tmp_path / "ack_direction.pcap"
    _make_rtp_probe_pcap(PCAP_PATHS["g711a"], probe_path, probe_ssrc)
    hold_ssrc, resume_ssrc = 0xB0000010, 0xB0000011
    hold_probe, resume_probe = tmp_path / "hold.pcap", tmp_path / "resume.pcap"
    _make_rtp_probe_pcap(PCAP_PATHS["g711a"], hold_probe, hold_ssrc)
    _make_rtp_probe_pcap(PCAP_PATHS["g711a"], resume_probe, resume_ssrc)
    with (
        socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sink,
        socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as caller_sink,
    ):
        sink.bind(("127.0.0.1", 0))
        sink.setblocking(False)
        caller_sink.bind(("127.0.0.1", 0))
        caller_sink.setblocking(False)
        caller_xml = render_scenario(
            "reinvite_offerless_caller.xml.j2",
            scenario_name=scenario_name,
            ack_direction=ack_direction,
            probe_pcap_path=probe_path,
            hold_first=hold_first,
            ack_zero_address=ack_zero_address,
            caller_rtp_sink_port=caller_sink.getsockname()[1],
        )
        callee_xml = render_scenario(
            "callee.xml.j2",
            scenario_name=scenario_name,
            rtp_sink_port=sink.getsockname()[1],
            timed_probes=[(3500, hold_probe), (1500, resume_probe)] if hold_first else [(2500, resume_probe)],
        )
        run_sipp_pair(caller_xml, callee_xml, trace=True)
        received = set()
        while True:
            try:
                packet, _ = sink.recvfrom(2048)
            except BlockingIOError:
                break
            if len(packet) >= 12 and packet[0] >> 6 == 2:
                received.add(struct.unpack_from(">I", packet, 8)[0])
        caller_received = set()
        while True:
            try:
                packet, _ = caller_sink.recvfrom(2048)
            except BlockingIOError:
                break
            if len(packet) >= 12 and packet[0] >> 6 == 2:
                caller_received.add(struct.unpack_from(">I", packet, 8)[0])
    assert (probe_ssrc in received) == (not ack_zero_address and ack_direction in {"sendrecv", "sendonly"}), (
        f"incorrect RTP forwarding after {ack_direction} answer in ACK"
    )
    assert hold_ssrc not in caller_received, "sendonly hold RTP incorrectly reached the caller"
    assert (resume_ssrc in caller_received) == (not ack_zero_address and ack_direction in {"sendrecv", "recvonly"}), (
        f"incorrect RTP forwarding toward caller after {ack_direction} answer in ACK"
    )

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_reinvite_new_port(sbc_engine, render_scenario, run_sipp_pair):
    """A mid-call re-INVITE that keeps the same codec but moves the caller's
    own RTP port is answered locally on that leg (200 OK) with the relay
    retargeted, without being forwarded to the callee."""
    scenario_name = "reinvite_new_port"
    caller_xml = render_scenario("reinvite_new_port_caller.xml.j2", scenario_name=scenario_name)
    callee_xml = render_scenario("callee.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_reinvite_new_codec(sbc_engine, render_scenario, run_sipp_pair):
    """A mid-call re-INVITE that switches the caller's codec (PCMU -> G722) is
    answered locally on that leg with the new codec, without being forwarded
    to the callee (which stays on PCMU), and the relay switches to
    transcoding for the rest of the call."""
    scenario_name = "reinvite_new_codec"
    caller_xml = render_scenario(
        "reinvite_new_codec_caller.xml.j2", scenario_name=scenario_name, g722_pcap_path=PCAP_PATHS["g722"]
    )
    callee_xml = render_scenario("callee.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


@pytest.mark.parametrize(
    ("legacy_zero_address", "hold_direction", "hold_answer_direction"),
    [
        pytest.param(False, "sendonly", "recvonly", id="cisco-sendonly-hold-resume"),
        pytest.param(True, "sendonly", "inactive", id="cisco-legacy-zero-address-hold-resume"),
    ],
)
def test_b2bua_reinvite_hold_directions(
    sbc_engine, render_scenario, run_sipp_pair, legacy_zero_address, hold_direction, hold_answer_direction, tmp_path
):
    """Cisco-style sendonly/legacy zero-address hold and RFC 3264 direction
    inversion are answered locally; recvonly, inactive, and sendrecv resume
    are checked for both SDP answers and RTP relay gating."""
    scenario_name = "reinvite_hold_directions"
    probe_ssrcs = {
        "caller_sendonly": 0xA0000001,
        "caller_recvonly": 0xA0000002,
        "caller_inactive": 0xA0000003,
        "caller_resume": 0xA0000004,
        "callee_sendonly": 0xB0000001,
        "callee_recvonly": 0xB0000002,
        "callee_inactive": 0xB0000003,
        "callee_resume": 0xB0000004,
    }
    probe_pcaps = {}
    for name, ssrc in probe_ssrcs.items():
        probe_path = tmp_path / f"{name}.pcap"
        _make_rtp_probe_pcap(PCAP_PATHS["g711a"], probe_path, ssrc)
        probe_pcaps[name] = probe_path

    with (
        socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as callee_rtp_sink,
        socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as caller_rtp_sink,
    ):
        callee_rtp_sink.bind(("127.0.0.1", 0))
        caller_rtp_sink.bind(("127.0.0.1", 0))
        callee_rtp_sink.setblocking(False)
        caller_rtp_sink.setblocking(False)
        caller_xml = render_scenario(
            "reinvite_hold_directions_caller.xml.j2",
            scenario_name=scenario_name,
            legacy_zero_address=legacy_zero_address,
            hold_direction=hold_direction,
            hold_answer_direction=hold_answer_direction,
            caller_rtp_sink_port=caller_rtp_sink.getsockname()[1],
            sendonly_pcap_path=probe_pcaps["caller_sendonly"],
            recvonly_pcap_path=probe_pcaps["caller_recvonly"],
            inactive_pcap_path=probe_pcaps["caller_inactive"],
            resume_pcap_path=probe_pcaps["caller_resume"],
        )
        callee_xml = render_scenario(
            "callee_signaling_only.xml.j2",
            scenario_name=scenario_name,
            rtp_sink_port=callee_rtp_sink.getsockname()[1],
            sendonly_pcap_path=probe_pcaps["callee_sendonly"],
            recvonly_pcap_path=probe_pcaps["callee_recvonly"],
            inactive_pcap_path=probe_pcaps["callee_inactive"],
            resume_pcap_path=probe_pcaps["callee_resume"],
        )
        run_sipp_pair(caller_xml, callee_xml, trace=True)

        def received_ssrcs(rtp_sink: socket.socket) -> set[int]:
            received = set()
            while True:
                try:
                    packet, _ = rtp_sink.recvfrom(2048)
                except BlockingIOError:
                    break
                if len(packet) >= 12 and packet[0] >> 6 == 2:
                    received.add(struct.unpack_from(">I", packet, 8)[0])
            return received

        callee_received = received_ssrcs(callee_rtp_sink)
        caller_received = received_ssrcs(caller_rtp_sink)

    if legacy_zero_address:
        assert probe_ssrcs["caller_sendonly"] not in callee_received, "legacy zero-address hold RTP reached the callee"
    else:
        assert probe_ssrcs["caller_sendonly"] in callee_received, "sendonly RTP was not relayed to the callee"
    assert probe_ssrcs["caller_recvonly"] not in callee_received, "recvonly RTP incorrectly reached the callee"
    assert probe_ssrcs["caller_inactive"] not in callee_received, "inactive RTP incorrectly reached the callee"
    assert probe_ssrcs["caller_resume"] in callee_received, "sendrecv RTP was not relayed after resume"

    assert probe_ssrcs["callee_sendonly"] not in caller_received, "sendonly hold RTP incorrectly reached the caller"
    assert probe_ssrcs["callee_recvonly"] in caller_received, "recvonly RTP was not relayed to the caller"
    assert probe_ssrcs["callee_inactive"] not in caller_received, "inactive RTP incorrectly reached the caller"
    assert probe_ssrcs["callee_resume"] in caller_received, "sendrecv RTP was not relayed to the caller after resume"

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def _assert_hold_timeout_removed(sbc_engine, caller_xml: Path) -> None:
    messages = caller_xml.with_suffix(".messages.log").read_text()
    match = re.search(r"^Call-ID:\s*(\S+)", messages, re.MULTILINE)
    assert match is not None, messages
    call_id = match.group(1)
    expected = {stage: f"[{call_id}] {message}" for stage, message in _HOLD_TIMEOUT_LOG_MESSAGES.items()}
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        lines = sbc_engine.log_lines[sbc_engine.log_start :]
        if any(expected["destroyed"] in line for line in lines):
            break
        time.sleep(0.05)
    else:
        pytest.fail(f"session {call_id} was not removed and destroyed:\n{sbc_engine.log_tail()}")

    assert sum(expected["timeout"] in line for line in lines) == 1, sbc_engine.log_tail()
    assert any(expected["cleanup"] in line for line in lines), sbc_engine.log_tail()
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize("sbc_engine", [_HOLD_TIMEOUT_SETTINGS], indirect=True, ids=["5s-hold-limit"])
@pytest.mark.parametrize("direction", ["sendonly", "inactive"])
def test_b2bua_hold_timeout_terminates_and_removes_call(sbc_engine, render_scenario, run_sipp_pair, direction):
    caller_xml = render_scenario(
        "hold_timeout_caller.xml.j2",
        scenario_name="hold_timeout",
        media_steps=[{"direction": direction, "pause_ms": 0}],
    )
    callee_xml = render_scenario("callee.xml.j2", scenario_name="hold_timeout")

    run_sipp_pair(caller_xml, callee_xml, trace=True)
    _assert_hold_timeout_removed(sbc_engine, caller_xml)


@pytest.mark.parametrize("sbc_engine", [_HOLD_TIMEOUT_SETTINGS], indirect=True, ids=["5s-hold-limit"])
def test_b2bua_hold_timeout_resets_after_resume(sbc_engine, render_scenario, run_sipp_pair):
    # Each 3s hold leaves 2s headroom; the 6s resume crosses the old deadline and total hold exceeds 5s.
    caller_xml = render_scenario(
        "hold_timeout_caller.xml.j2",
        scenario_name="hold_timeout_resume",
        media_steps=[
            {"direction": "sendonly", "pause_ms": 3000},
            {"direction": "sendrecv", "pause_ms": 6000},
            {"direction": "sendonly", "pause_ms": 3000},
            {"direction": "sendonly", "pause_ms": 0},
        ],
    )
    callee_xml = render_scenario("callee.xml.j2", scenario_name="hold_timeout_resume")

    # Successful re-INVITEs prove the same dialog survived the old deadline and cumulative hold limit.
    run_sipp_pair(caller_xml, callee_xml, trace=True)
    _assert_hold_timeout_removed(sbc_engine, caller_xml)


@pytest.mark.parametrize("sbc_engine", [_HOLD_TIMEOUT_SETTINGS], indirect=True, ids=["5s-hold-limit"])
@pytest.mark.parametrize("resume", [False, True], ids=["expires", "resumes"])
def test_b2bua_initial_hold(sbc_engine, render_scenario, run_sipp_pair, resume):
    caller_xml = render_scenario(
        "hold_timeout_caller.xml.j2",
        scenario_name="initial_hold",
        initial_direction="sendonly",
        initial_pause_ms=1000,
        media_steps=[{"direction": "sendrecv", "pause_ms": 6000}] if resume else [],
        caller_hangs_up=resume,
    )
    callee_xml = render_scenario("callee.xml.j2", scenario_name="initial_hold", answer_direction="recvonly")

    run_sipp_pair(caller_xml, callee_xml, trace=True)
    if not resume:
        _assert_hold_timeout_removed(sbc_engine, caller_xml)
    else:
        assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def test_b2bua_caller_prack(sbc_engine, render_scenario, run_sipp_pair):
    """Issue #123: an INVITE that requires 100rel gets reliable provisional
    responses on the caller-facing leg -- the SBC's 180 carries RSeq and
    Require: 100rel, the caller's PRACK is acknowledged, and the call
    completes normally afterward."""
    scenario_name = "caller_prack"
    caller_xml = render_scenario("caller_prack.xml.j2", scenario_name=scenario_name)
    callee_xml = render_scenario("callee_delayed_200.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_update_before_answer(sbc_engine, render_scenario, run_sipp_pair):
    """Issue #116 / RFC 3311 S5.1: an offer-bearing UPDATE sent before the
    initial INVITE's final response (right after the 180) is rejected --
    this leg's own initial-INVITE offer is still outstanding, and the SBC's
    reliable provisional responses (issue #123) never carry SDP, so that
    precondition can never be satisfied here -- and the original call still
    completes normally afterward."""
    scenario_name = "update_before_answer"
    caller_xml = render_scenario("update_before_answer_caller.xml.j2", scenario_name=scenario_name)
    callee_xml = render_scenario("callee.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_callee_prack_183(sbc_engine, render_scenario, run_sipp_pair):
    """Issue #123: the callee-facing leg now advertises 100rel, so a callee
    that answers reliably (183 + SDP) gets PRACKed and its early answer is
    staged rather than lost. Issue #214: that answer is relayed to the
    caller as its own 183. The two legs' 100rel negotiations are
    independent, though: caller.xml.j2 never requires 100rel on this leg,
    so PJSIP cannot mark it reliably confirmed and the 200 OK must still
    repeat the answer (RFC 6337) -- see test_b2bua_caller_and_callee_prack
    for the case where the caller leg is reliable too, which is the one
    where the 200 OK must NOT repeat it (RFC 3262 S5)."""
    scenario_name = "callee_prack_183"
    caller_xml = render_scenario("caller.xml.j2", scenario_name=scenario_name)
    callee_xml = render_scenario("callee_prack_183.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_early_media(sbc_engine, render_scenario, run_sipp_pair):
    """Issue #214: a callee answering with an unreliable 183 + SDP (no
    Require: 100rel -- the production-common shape, see the captured Cisco
    CUCM INVITE) gets that answer relayed to the caller as its own 183, with
    real RTP flowing before the 200 OK. The following 200 OK on both legs
    stays bodiless, and the call completes normally."""
    scenario_name = "early_media"
    caller_xml = render_scenario("caller_early_media.xml.j2", scenario_name=scenario_name)
    callee_xml = render_scenario("callee_early_media.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_caller_and_callee_prack(sbc_engine, render_scenario, run_sipp_pair):
    """Issue #214: when BOTH legs' 100rel negotiations are reliable -- the
    callee answers reliably (183 + SDP, callee_prack_183.xml.j2) and the
    caller itself requires 100rel too -- the callee's early answer is
    relayed to the caller as its own reliable 183, and because this leg's
    own negotiation is thereby confirmed, the 200 OK must NOT repeat the
    SDP (RFC 3262 S5). This is the one case where a duplicated SDP body
    would actually violate the protocol, unlike test_b2bua_callee_prack_183
    and test_b2bua_early_media, where the caller leg isn't reliable and
    RFC 6337 requires the answer to be repeated."""
    scenario_name = "caller_and_callee_prack"
    caller_xml = render_scenario("caller_prack_early_media.xml.j2", scenario_name=scenario_name)
    callee_xml = render_scenario("callee_prack_183.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_update_early_media(sbc_engine, render_scenario, run_sipp_pair):
    """Issue #211: a caller that only advertised Supported: 100rel (never
    Require) gets its early answer relayed unreliably on a 183 (#219). The
    SBC's own gate for #211 opens as soon as that early answer went out --
    long before the call is Established -- so an offer-bearing UPDATE right
    after the 183 switches this leg's codec (PCMU -> G722) mid-ringback. The
    INVITE's own final 200 OK must carry that new codec, not replay the 183's
    now-stale answer (see Inv::answer_with_active_local())."""
    scenario_name = "update_early_media"
    caller_xml = render_scenario(
        "update_early_media_caller.xml.j2", scenario_name=scenario_name, g722_pcap_path=PCAP_PATHS["g722"]
    )
    callee_xml = render_scenario("callee_early_media.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_update_early_media_prack(sbc_engine, render_scenario, run_sipp_pair):
    """Issue #211: a caller that requires 100rel PRACKs the SBC's relayed
    early answer (#123/#214), resolving this leg's own negotiator well before
    the callee has sent a final response to the initial INVITE. An
    offer-bearing UPDATE right after the PRACK switches this leg's codec
    (PCMU -> G722) during that early dialog, and the INVITE's own final 200 OK
    still must not repeat the SDP (RFC 3262 S5), unaffected by the codec
    change in between."""
    scenario_name = "update_early_media_prack"
    caller_xml = render_scenario(
        "update_early_media_prack_caller.xml.j2", scenario_name=scenario_name, g722_pcap_path=PCAP_PATHS["g722"]
    )
    callee_xml = render_scenario("callee_prack_183.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_update_early_media_callee(sbc_engine, render_scenario, run_sipp_pair):
    """Issue #211: the callee leg accepts an early-dialog UPDATE too, not
    just the caller leg -- the callee itself sends an offer-bearing UPDATE
    (PCMU -> G722) right after PRACKing its own reliable early answer,
    before it has even sent a final response to the initial INVITE. Answered
    locally through the same negotiate_mid_dialog_offer() path, biased
    toward the caller's already-relayed codec, and exercises the relay's
    transcode path (caller stays PCMU, callee switches to G722)."""
    scenario_name = "update_early_media_callee"
    caller_xml = render_scenario("caller.xml.j2", scenario_name=scenario_name)
    callee_xml = render_scenario(
        "callee_update_early_media.xml.j2", scenario_name=scenario_name, g722_pcap_path=PCAP_PATHS["g722"]
    )

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


def test_b2bua_update_new_codec(sbc_engine, render_scenario, run_sipp_pair):
    """Issue #116: a mid-call UPDATE that switches the caller's codec
    (PCMU -> G722) is answered locally on that leg with the new codec,
    without being forwarded to the callee (which stays on PCMU), and the
    relay switches to transcoding for the rest of the call -- same as
    reinvite_new_codec, but via UPDATE (RFC 3311) instead of re-INVITE."""
    scenario_name = "update_new_codec"
    caller_xml = render_scenario(
        "update_new_codec_caller.xml.j2", scenario_name=scenario_name, g722_pcap_path=PCAP_PATHS["g722"]
    )
    callee_xml = render_scenario("callee.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"
    _log.info("scenario '%s' passed", scenario_name)


# Issue #104: SIP REGISTER (RFC 3261). registered_user comes from
# conftest.py's session-scoped sip_users fixture, seeded into the engine's
# UsersStore before it starts -- these tests exercise the full digest
# challenge/verify path against that real credential, not a mock.


def test_b2bua_register_correct_credentials(sbc_engine, render_scenario, run_sipp_register, registered_user):
    scenario_xml = render_scenario(
        "register.xml.j2",
        scenario_name="register_correct_credentials",
        username=registered_user.username,
        realm=registered_user.realm,
        password=registered_user.password,
        expires=90,
        expected_status=200,
    )

    run_sipp_register(scenario_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during REGISTER:\n{sbc_engine.log_tail()}"
    _log.info("scenario 'register_correct_credentials' passed")


def test_b2bua_register_wrong_password(sbc_engine, render_scenario, run_sipp_register, registered_user):
    scenario_xml = render_scenario(
        "register.xml.j2",
        scenario_name="register_wrong_password",
        username=registered_user.username,
        realm=registered_user.realm,
        password="not-the-real-password",
        expires=90,
        expected_status=403,
    )

    run_sipp_register(scenario_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during REGISTER:\n{sbc_engine.log_tail()}"
    _log.info("scenario 'register_wrong_password' passed")


def test_b2bua_register_expires_too_short(sbc_engine, render_scenario, run_sipp_register, registered_user):
    """Below settings.toml's [registrar] min_expires_s (60 in this suite's
    generated settings, see conftest.py's sbc_engine fixture) -> 423
    Interval Too Brief rather than a shortened grant."""
    scenario_xml = render_scenario(
        "register.xml.j2",
        scenario_name="register_expires_too_short",
        username=registered_user.username,
        realm=registered_user.realm,
        password=registered_user.password,
        expires=10,
        expected_status=423,
    )

    run_sipp_register(scenario_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during REGISTER:\n{sbc_engine.log_tail()}"
    _log.info("scenario 'register_expires_too_short' passed")


def test_b2bua_register_deregister(sbc_engine, render_scenario, run_sipp_register, registered_user):
    """Expires: 0 removes the binding and still gets a 200 OK (RFC 3261
    10.3) -- not a rejection, and not subject to min_expires_s."""
    scenario_xml = render_scenario(
        "register.xml.j2",
        scenario_name="register_deregister",
        username=registered_user.username,
        realm=registered_user.realm,
        password=registered_user.password,
        expires=0,
        expected_status=200,
    )

    run_sipp_register(scenario_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during REGISTER:\n{sbc_engine.log_tail()}"
    _log.info("scenario 'register_deregister' passed")


_isolated_register_engine = pytest.mark.parametrize(
    "sbc_engine", [{"sip.source_rate_limit": {"exempt_cidrs": []}}],
    indirect=True, scope="function", ids=["owned-engine"],
)


@pytest.fixture
def render_register(render_scenario, registered_user):
    def render(name, user=registered_user, **overrides):
        params = {
            "username": user.username,
            "realm": user.realm,
            "password": user.password,
            "expires": 90,
            "expected_status": 200,
        }
        return render_scenario(
            "register.xml.j2", filename=f"{name}.xml", scenario_name=name, **(params | overrides)
        )

    return render


def test_b2bua_register_unknown_digest_username(render_register, run_sipp_register):
    run_sipp_register(render_register("unknown_digest_username", digest_username="unknown-user", expected_status=403))


@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_below_lockout_threshold(sbc_engine, render_register, run_sipp_register):
    wrong_password = render_register("wrong_password", password="wrong-password", expected_status=403)
    run_sipp_register(wrong_password, calls=4)
    run_sipp_register(render_register("valid_after_four_failures"))


@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_challenges_do_not_count_as_failures(sbc_engine, render_register, run_sipp_register):
    run_sipp_register(render_register("challenge_only", challenge_only=True), calls=5)
    run_sipp_register(render_register("valid_after_challenges"))


@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_wrong_aor_rejected(
    sbc_engine, render_register, run_sipp_register, other_registered_user
):
    wrong_aor = render_register("wrong_aor", to_username=other_registered_user.username, expected_status=403)
    run_sipp_register(wrong_aor, calls=5)
    run_sipp_register(render_register("valid_after_wrong_aor"))
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_failed_retransmissions_count_once(sbc_engine, render_register, run_sipp_register, tmp_path):
    replay = render_register("replay", password="wrong-password", expected_status=403, replays=4)
    trace = tmp_path / "replay-messages.log"
    run_sipp_register(replay, message_file=trace, retransmit=False)

    requests = re.findall(r"^REGISTER [^\n]+\n(?:[^\n]+\n)+", trace.read_text(), re.MULTILINE)
    authenticated = [request for request in requests if "\nAuthorization:" in request]
    assert len(authenticated) == 5
    assert all(request == authenticated[0] for request in authenticated)
    run_sipp_register(render_register("valid_after_replays"))


@pytest.mark.slow
@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_failures_age_out_of_rolling_window(sbc_engine, render_register, run_sipp_register):
    wrong_password = render_register("wrong_password", password="wrong-password", expected_status=403)
    run_sipp_register(wrong_password)
    time.sleep(61)
    run_sipp_register(wrong_password, calls=4)
    run_sipp_register(render_register("valid_after_failure_window"))


@pytest.fixture
def run_register_failures(render_register, run_sipp_register):
    def run(user, count):
        scenario = render_register(
            f"{user.username}_wrong_password", user=user, password="wrong-password", expected_status=403
        )
        run_sipp_register(scenario, calls=count, rate=2, retransmit=False)

    return run


def _register_trace_messages(trace):
    return re.findall(
        r"^(?:REGISTER [^\n]+ SIP/2\.0|SIP/2\.0 [^\n]+)\n[^\n]+(?:\n[^\n]+)*",
        trace.read_text(),
        re.MULTILINE,
    )


@pytest.fixture
def assert_register_silence(ports, render_register, run_sipp_register, tmp_path):
    def assert_silence(name, *, authenticated_probe=False, authorization=None, **overrides):
        if authorization is not None:
            overrides["authorization"] = authorization
        scenario = render_register(
            name, expect_silence=True, authenticated_probe=authenticated_probe, **overrides
        )
        trace = tmp_path / f"{name}-messages.log"
        run_sipp_register(scenario, source_port=ports.caller_port, message_file=trace, retransmit=False)
        messages = _register_trace_messages(trace)
        requests = [message for message in messages if message.startswith("REGISTER ")]
        assert len(requests) == (2 if authenticated_probe else 1), trace.read_text()
        probe = requests[-1]
        assert ("\nAuthorization:" in probe) == (authenticated_probe or authorization is not None), probe
        probe_id = (_header_value(probe, "Call-ID"), _header_value(probe, "CSeq"))
        responses = [
            message for message in messages
            if message.startswith("SIP/2.0 ")
            and (_header_value(message, "Call-ID"), _header_value(message, "CSeq")) == probe_id
        ]
        assert not responses, trace.read_text()

    return assert_silence


@pytest.fixture
def prepare_register_authorization(render_register, run_sipp_register, tmp_path):
    def prepare(user):
        trace = tmp_path / "prelockout-challenge.log"
        challenge = render_register("prelockout_challenge", user=user, challenge_only=True)
        run_sipp_register(challenge, message_file=trace, retransmit=False)
        (response,) = [message for message in _register_trace_messages(trace) if message.startswith("SIP/2.0 401 ")]
        authenticate = _header_value(response, "WWW-Authenticate")
        nonce = re.search(r'nonce="([^"]+)"', authenticate).group(1)
        uri = f"sip:{user.realm}"
        ha2 = hashlib.md5(f"REGISTER:{uri}".encode()).hexdigest()
        digest = hashlib.md5(f"{user.ha1}:{nonce}:{ha2}".encode()).hexdigest()
        return (
            f'Digest username="{user.username}", realm="{user.realm}", nonce="{nonce}", '
            f'uri="{uri}", response="{digest}", algorithm=MD5'
        )

    return prepare


@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_pair_lockout_leaves_other_users_eligible(
    sbc_engine, registered_user, other_registered_user, render_register, run_sipp_register, run_register_failures
):
    run_register_failures(registered_user, 5)
    run_sipp_register(render_register("fresh_challenge_after_pair_lockout", challenge_only=True), retransmit=False)
    run_sipp_register(render_register("bob_valid_after_alice_lockout", user=other_registered_user))


@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_success_clears_pair_history(
    sbc_engine, registered_user, render_register, run_sipp_register, run_register_failures
):
    run_register_failures(registered_user, 4)
    run_sipp_register(render_register("alice_first_success"))
    run_register_failures(registered_user, 4)
    run_sipp_register(render_register("alice_second_success"))


@pytest.mark.slow
@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_fifth_failure_blocks_pair(
    sbc_engine, registered_user, render_register, run_sipp_register, run_register_failures, assert_register_silence
):
    run_register_failures(registered_user, 5)
    assert_register_silence("alice_blocked_from_different_port", authenticated_probe=True)
    run_sipp_register(render_register("alice_valid_from_other_ip"), source_ip="127.0.0.2")


@pytest.fixture
def register_first_29_failures(register_lockout_users, run_register_failures):
    def send_failures():
        for user in register_lockout_users[1:]:
            run_register_failures(user, 5)
        run_register_failures(register_lockout_users[0], 4)

    return send_failures


@pytest.mark.requires_stub
@pytest.mark.parametrize(
    "sbc_engine", [{"registrar.ip_lockout": {"failure_limit": 2}}],
    indirect=True, scope="function", ids=["custom-ip-lockout"],
)
def test_b2bua_register_ip_lockout_threshold_from_toml(
    sbc_engine, registered_user, run_register_failures, assert_register_silence
):
    run_register_failures(registered_user, 2)
    assert_register_silence("challenge_blocked_by_custom_ip_lockout")
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.slow
@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_thirtieth_failure_blocks_source_ip(
    sbc_engine, registered_user, register_probe_user, render_register, run_sipp_register, run_register_failures,
    register_first_29_failures, prepare_register_authorization, assert_register_silence,
):
    register_first_29_failures()
    # Use an account with no pair history so the authenticated probe isolates the IP policy.
    authorization = prepare_register_authorization(register_probe_user)
    run_register_failures(registered_user, 1)
    assert_register_silence("challenge_blocked_by_ip")
    assert_register_silence("valid_digest_blocked_by_ip", user=register_probe_user, authorization=authorization)
    valid = render_register("valid_from_other_ip", user=register_probe_user, authorization=authorization)
    run_sipp_register(valid, source_ip="127.0.0.2")


@pytest.mark.slow
@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_success_preserves_ip_history(
    sbc_engine, registered_user, render_register, run_sipp_register, run_register_failures,
    register_first_29_failures, assert_register_silence,
):
    register_first_29_failures()
    run_sipp_register(render_register("alice_valid_after_29_failures"))
    run_register_failures(registered_user, 1)
    assert_register_silence("challenge_blocked_after_success")


@pytest.fixture
def assert_register_lockout_expiry(
    registered_user, render_register, run_sipp_register, run_register_failures, assert_register_silence
):
    def assert_expiry(duration, *, authenticated_probe):
        before_failure = time.monotonic()
        run_register_failures(registered_user, 1)
        after_failure = time.monotonic()

        time.sleep(max(0, before_failure + duration - 5 - time.monotonic()))
        assert_register_silence("blocked_shortly_before_expiry", authenticated_probe=authenticated_probe)
        time.sleep(max(0, after_failure + duration + 1 - time.monotonic()))
        scenario = render_register("register_after_lockout_expiry", challenge_only=not authenticated_probe)
        run_sipp_register(scenario, retransmit=False)

    return assert_expiry


@pytest.mark.slow
@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_pair_lockout_expiry(
    sbc_engine, registered_user, run_register_failures, assert_register_lockout_expiry
):
    run_register_failures(registered_user, 4)
    assert_register_lockout_expiry(300, authenticated_probe=True)


@pytest.mark.slow
@pytest.mark.requires_stub
@_isolated_register_engine
def test_b2bua_register_ip_lockout_expiry(
    sbc_engine, register_first_29_failures, assert_register_lockout_expiry
):
    register_first_29_failures()
    assert_register_lockout_expiry(600, authenticated_probe=False)


def test_b2bua_refer_rejected_by_peer(sbc_engine, render_scenario, run_sipp_pair):
    scenario_name = "refer_rejected_by_peer"
    caller_xml = render_scenario(
        "refer_rejected_caller.xml.j2",
        scenario_name=scenario_name,
        holds_ms=[1000],
        expected_refer_status=486,
        send_colliding_refer=False,
        bye_during_refer=False,
    )
    callee_xml = render_scenario(
        "refer_rejected_callee.xml.j2", scenario_name=scenario_name, peer_accepts=False
    )

    callee_messages = run_sipp_pair(caller_xml, callee_xml, trace_callee_messages=True)

    assert callee_messages is not None
    _assert_replaces_translated_to_callee_dialog(callee_messages)
    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"


@pytest.mark.parametrize("send_colliding_refer", [False, True], ids=["accepted", "busy_collision"])
def test_b2bua_refer_accepted(sbc_engine, render_scenario, run_sipp_pair, send_colliding_refer):
    scenario_name = "refer_busy_collision" if send_colliding_refer else "refer_accepted_by_peer"
    caller_xml = render_scenario(
        "refer_rejected_caller.xml.j2",
        scenario_name=scenario_name,
        holds_ms=[1000],
        expected_refer_status=200,
        send_colliding_refer=send_colliding_refer,
        bye_during_refer=False,
    )
    callee_xml = render_scenario(
        "refer_rejected_callee.xml.j2",
        scenario_name=scenario_name,
        peer_accepts=True,
        final_notify_delay_ms=1000 if send_colliding_refer else 100,
        notify_status=200,
        bye_during_refer=False,
    )

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"


@pytest.mark.parametrize(
    ("case", "refer_to_value", "expected_status"),
    [
        ("missing", None, 400),
        ("malformed_uri", "not-a-sip-uri", 400),
        ("garbled_replaces", "<sip:transfer@example.com?Replaces=call%ZZid>", 400),
        (
            "unknown_replaces_dialog",
            "<sip:transfer@example.com?Replaces=missing%3Bto-tag%3Dmissing%3Bfrom-tag%3Dmissing>",
            481,
        ),
    ],
)
def test_b2bua_refer_invalid_refer_to(
    sbc_engine, render_scenario, run_sipp_pair, case, refer_to_value, expected_status
):
    scenario_name = f"refer_{case}"
    caller_xml = render_scenario(
        "refer_invalid_caller.xml.j2",
        scenario_name=scenario_name,
        refer_to_value=refer_to_value,
        expected_status=expected_status,
    )
    callee_xml = render_scenario("callee.xml.j2", scenario_name=scenario_name)

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"


def test_b2bua_refer_failure_notify(sbc_engine, render_scenario, run_sipp_pair):
    scenario_name = "refer_failure_notify"
    caller_xml = render_scenario(
        "refer_rejected_caller.xml.j2",
        scenario_name=scenario_name,
        holds_ms=[1000],
        expected_refer_status=503,
        send_colliding_refer=False,
        bye_during_refer=False,
    )
    callee_xml = render_scenario(
        "refer_rejected_callee.xml.j2",
        scenario_name=scenario_name,
        peer_accepts=True,
        final_notify_delay_ms=100,
        notify_status=503,
        bye_during_refer=False,
    )

    run_sipp_pair(caller_xml, callee_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"


def test_b2bua_bye_during_refer(sbc_engine, render_scenario, run_sipp_pair):
    scenario_name = "bye_during_refer"
    caller_xml = render_scenario(
        "refer_rejected_caller.xml.j2",
        scenario_name=scenario_name,
        holds_ms=[],
        expected_refer_status=200,
        send_colliding_refer=False,
        bye_during_refer=True,
    )
    callee_xml = render_scenario(
        "refer_rejected_callee.xml.j2",
        scenario_name=scenario_name,
        peer_accepts=True,
        final_notify_delay_ms=0,
        notify_status=200,
        bye_during_refer=True,
    )

    run_sipp_pair(caller_xml, callee_xml)

    if sbc_engine.process is not None:
        assert "REFER failed" in sbc_engine.log_tail()
    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"


def test_b2bua_refer_out_of_dialog(sbc_engine, render_scenario, run_sipp_client):
    scenario_xml = render_scenario("refer_out_of_dialog.xml.j2", scenario_name="refer_out_of_dialog")

    run_sipp_client(scenario_xml)

    assert not sbc_engine.has_error_logs(), f"engine logged an error during REFER:\n{sbc_engine.log_tail()}"


def _raw_sdp(port: int, *, ip: str = "127.0.0.1", version: int = 1, direction: str = "sendrecv") -> str:
    return (
        f"v=0\r\no=- 1 {version} IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 {ip}\r\nt=0 0\r\n"
        f"m=audio {port} RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\na={direction}\r\n"
    )


def _header_line(message: str, name: str) -> str:
    return re.search(rf"^{name}:.*$", message, re.MULTILINE | re.IGNORECASE).group(0).rstrip()


def _header_value(message: str, name: str) -> str:
    match = re.search(rf"^{re.escape(name)}:\s*(.*?)\s*$", message, re.MULTILINE | re.IGNORECASE)
    assert match is not None, f"missing {name} header:\n{message}"
    return match.group(1)


def _sip_method(message: str) -> str | None:
    match = re.match(r"([A-Z]+)\s+\S+\s+SIP/2\.0", message)
    return match.group(1) if match else None


def _sip_status(message: str) -> int | None:
    match = re.match(r"SIP/2\.0\s+(\d{3})", message)
    return int(match.group(1)) if match else None


def _sip_cseq(message: str) -> tuple[int, str]:
    match = re.search(r"^CSeq:\s*(\d+)\s+([A-Z]+)", message, re.MULTILINE | re.IGNORECASE)
    assert match is not None, f"missing CSeq header:\n{message}"
    return int(match.group(1)), match.group(2).upper()


def _sip_tag(message: str, header: str) -> str:
    match = re.search(r";tag=([^;>\s]+)", _header_value(message, header), re.IGNORECASE)
    assert match is not None, f"missing {header} tag:\n{message}"
    return match.group(1)


@dataclass
class _SipDatagram:
    text: str
    source: tuple[str, int]


@dataclass
class _InboundDialog:
    call_id: str
    from_tag: str
    invite: str
    provisional: str | None = None
    final: str | None = None

    @property
    def to_tag(self) -> str:
        assert self.provisional is not None or self.final is not None
        return _sip_tag(self.final or self.provisional or "", "To")


class _RawSipPeer:
    """Small message-driven SIP endpoint used when one test needs several concurrent dialogs."""

    def __init__(self, sbc_port: int, local_port: int = 0, *, local_ip: str = "127.0.0.1") -> None:
        self._sbc = ("127.0.0.1", sbc_port)
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.bind((local_ip, local_port))
        self._ip, self._port = self._sock.getsockname()
        self._pending: list[_SipDatagram] = []

    def close(self) -> None:
        self._sock.close()

    def send(self, message: str) -> None:
        self._sock.sendto(message.encode(), self._sbc)

    def _receive(self, predicate, timeout_s: float = 5.0) -> _SipDatagram:
        for index, datagram in enumerate(self._pending):
            if predicate(datagram.text):
                return self._pending.pop(index)

        deadline = time.monotonic() + timeout_s
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                pytest.fail("timed out waiting for a matching SIP message")
            self._sock.settimeout(remaining)
            try:
                data, source = self._sock.recvfrom(65535)
            except TimeoutError:
                pytest.fail("timed out waiting for a matching SIP message")
            datagram = _SipDatagram(data.decode(errors="replace"), source)
            if predicate(datagram.text):
                return datagram
            self._pending.append(datagram)

    def request(self, method: str, call_id: str | None = None, timeout_s: float = 5.0) -> _SipDatagram:
        return self._receive(
            lambda message: _sip_method(message) == method
            and (call_id is None or _header_value(message, "Call-ID") == call_id),
            timeout_s,
        )

    def response(
        self,
        cseq_method: str,
        call_id: str,
        status: int | None = None,
        timeout_s: float = 5.0,
        *,
        cseq: int | None = None,
    ) -> _SipDatagram:
        return self._receive(
            lambda message: _sip_status(message) is not None
            and _sip_cseq(message)[1] == cseq_method
            and _header_value(message, "Call-ID") == call_id
            and (status is None or _sip_status(message) == status)
            and (cseq is None or _sip_cseq(message)[0] == cseq),
            timeout_s,
        )

    def final_response(self, cseq_method: str, call_id: str, timeout_s: float = 5.0) -> _SipDatagram:
        return self._receive(
            lambda message: (_sip_status(message) or 0) >= 200
            and _sip_cseq(message)[1] == cseq_method
            and _header_value(message, "Call-ID") == call_id,
            timeout_s,
        )

    def assert_no_request(self, method: str, call_id: str | None = None, timeout_s: float = 0.25) -> None:
        self._assert_no_message(
            lambda message: _sip_method(message) == method
            and (call_id is None or _header_value(message, "Call-ID") == call_id),
            timeout_s,
        )

    def assert_no_response(self, call_id: str, timeout_s: float = 0.25) -> None:
        self._assert_no_message(
            lambda message: _sip_status(message) is not None and _header_value(message, "Call-ID") == call_id,
            timeout_s,
        )

    def _assert_no_message(self, predicate, timeout_s: float) -> None:
        for datagram in self._pending:
            assert not predicate(datagram.text), f"unexpected SIP message:\n{datagram.text}"
        deadline = time.monotonic() + timeout_s
        while (remaining := deadline - time.monotonic()) > 0:
            self._sock.settimeout(remaining)
            try:
                data, source = self._sock.recvfrom(65535)
            except TimeoutError:
                return
            datagram = _SipDatagram(data.decode(errors="replace"), source)
            assert not predicate(datagram.text), f"unexpected SIP message:\n{datagram.text}"
            self._pending.append(datagram)

    def register(self, user: SipUserFixture) -> None:
        call_id = uuid.uuid4().hex
        uri = f"sip:{user.realm}"
        aor = f"sip:{user.username}@{user.realm}"

        def send_register(cseq, authorization=None):
            lines = [
                f"REGISTER {uri} SIP/2.0",
                f"Via: SIP/2.0/UDP {self._ip}:{self._port};branch=z9hG4bK-{uuid.uuid4().hex}",
                f"From: <{aor}>;tag={call_id}",
                f"To: <{aor}>",
                f"Call-ID: {call_id}",
                f"CSeq: {cseq} REGISTER",
                f"Contact: <sip:{user.username}@{self._ip}:{self._port}>",
                "Max-Forwards: 70",
                "Expires: 120",
                "Content-Length: 0",
            ]
            if authorization:
                lines.append(f"Authorization: {authorization}")
            self.send("\r\n".join(lines) + "\r\n\r\n")

        send_register(1)
        challenge = self.response("REGISTER", call_id, 401).text
        nonce_match = re.search(r'nonce="([^"]+)"', _header_value(challenge, "WWW-Authenticate"))
        assert nonce_match is not None
        nonce = nonce_match.group(1)
        ha2 = hashlib.md5(f"REGISTER:{uri}".encode()).hexdigest()
        digest = hashlib.md5(f"{user.ha1}:{nonce}:{ha2}".encode()).hexdigest()
        send_register(
            2,
            f'Digest username="{user.username}", realm="{user.realm}", nonce="{nonce}", '
            f'uri="{uri}", response="{digest}", algorithm=MD5',
        )
        self.response("REGISTER", call_id, 200)

    def invite(
        self,
        *,
        destination: str = "service",
        replaces: str | None = None,
        early_only: bool = False,
        max_forwards: int = 70,
        body: str | None = None,
    ) -> _InboundDialog:
        call_id = f"raw-{uuid.uuid4().hex}@{self._ip}"
        from_tag = f"peer-{uuid.uuid4().hex[:12]}"
        branch = f"z9hG4bK-{uuid.uuid4().hex[:12]}"
        extra_headers = []
        if replaces is not None:
            suffix = ";early-only" if early_only else ""
            extra_headers.extend(["Require: replaces", f"Replaces: {replaces}{suffix}"])
        invite = self._build_request(
            "INVITE",
            call_id,
            from_tag,
            "",
            1,
            branch,
            extra_headers,
            _raw_sdp(41000) if body is None else body,
            destination,
            max_forwards=max_forwards,
        )
        self.send(invite)
        return _InboundDialog(call_id, from_tag, invite)

    def reinvite(self, dialog: _InboundDialog, cseq: int) -> _InboundDialog:
        offer = dialog.invite.split("\r\n\r\n", 1)[1]
        invite = self._build_request(
            "INVITE",
            dialog.call_id,
            dialog.from_tag,
            dialog.to_tag,
            cseq,
            f"z9hG4bK-{uuid.uuid4().hex[:12]}",
            [],
            offer,
        )
        self.send(invite)
        return _InboundDialog(dialog.call_id, dialog.from_tag, invite)

    def cancel(self, dialog: _InboundDialog) -> None:
        cancel = re.sub(r"^INVITE ", "CANCEL ", dialog.invite, count=1)
        cancel = re.sub(r"^CSeq:\s*(\d+)\s+INVITE", r"CSeq: \1 CANCEL", cancel, flags=re.MULTILINE)
        cancel = re.sub(r"Content-Type: application/sdp\r\n", "", cancel)
        cancel = re.sub(r"Content-Length: \d+\r\n\r\n.*", "Content-Length: 0\r\n\r\n", cancel, flags=re.DOTALL)
        self._sock.sendto(cancel.encode(), self._sbc)

    def ack(self, dialog: _InboundDialog, cseq: int | None = None) -> None:
        assert dialog.final is not None
        status = _sip_status(dialog.final)
        branch = (
            re.search(r"branch=([^;\s]+)", _header_value(dialog.invite, "Via"), re.IGNORECASE).group(1)
            if status is not None and status >= 300
            else f"z9hG4bK-{uuid.uuid4().hex[:12]}"
        )
        ack = self._build_request(
            "ACK",
            dialog.call_id,
            dialog.from_tag,
            dialog.to_tag,
            _sip_cseq(dialog.invite)[0] if cseq is None else cseq,
            branch,
            [],
            "",
        )
        self._sock.sendto(ack.encode(), self._sbc)

    def renegotiate(self, dialog: _InboundDialog, method: str, cseq: int, body: str) -> str:
        request = self._build_request(
            method, dialog.call_id, dialog.from_tag, dialog.to_tag, cseq,
            f"z9hG4bK-{uuid.uuid4().hex[:12]}", [], body,
        )
        self._sock.sendto(request.encode(), self._sbc)
        answer = self.response(method, dialog.call_id, 200).text
        assert _sip_cseq(answer) == (cseq, method)
        if method == "INVITE":
            self.ack(dialog, cseq)
        return answer

    def bye(self, dialog: _InboundDialog, cseq: int = 2) -> None:
        bye = self._build_request(
            "BYE",
            dialog.call_id,
            dialog.from_tag,
            dialog.to_tag,
            cseq,
            f"z9hG4bK-{uuid.uuid4().hex[:12]}",
            [],
            "",
        )
        self._sock.sendto(bye.encode(), self._sbc)

    def bye_from_callee(self, invite: _SipDatagram, response: str, cseq: int = 2) -> None:
        bye = self._build_request(
            "BYE",
            _header_value(invite.text, "Call-ID"),
            _sip_tag(response, "To"),
            _sip_tag(invite.text, "From"),
            cseq,
            f"z9hG4bK-{uuid.uuid4().hex[:12]}",
            [],
            "",
        )
        self.send(bye)

    def reply(self, request: _SipDatagram, status: int, *, to_tag: str | None = None, body: str = "") -> str:
        reasons = {
            100: "Trying",
            180: "Ringing",
            183: "Session Progress",
            200: "OK",
            404: "Not Found",
            481: "Call/Transaction Does Not Exist",
            486: "Busy Here",
            487: "Request Terminated",
            408: "Request Timeout",
            502: "Bad Gateway",
            503: "Service Unavailable",
            504: "Server Time-out",
        }
        to_line = _header_line(request.text, "To")
        if to_tag is not None and ";tag=" not in to_line:
            to_line += f";tag={to_tag}"
        lines = [
            f"SIP/2.0 {status} {reasons[status]}",
            *(via.rstrip() for via in re.findall(r"^Via:.*$", request.text, re.MULTILINE | re.IGNORECASE)),
            _header_line(request.text, "From"),
            to_line,
            _header_line(request.text, "Call-ID"),
            _header_line(request.text, "CSeq"),
            f"Contact: <sip:peer@{self._ip}:{self._port}>",
        ]
        if body:
            lines.append("Content-Type: application/sdp")
        response = "\r\n".join([*lines, f"Content-Length: {len(body)}"]) + "\r\n\r\n" + body
        self._sock.sendto(response.encode(), request.source)
        return response

    def _build_request(
        self,
        method: str,
        call_id: str,
        from_tag: str,
        to_tag: str,
        cseq: int,
        branch: str,
        extra_headers: list[str],
        body: str,
        destination: str = "service",
        *,
        max_forwards: int = 70,
    ) -> str:
        tagged_to = f";tag={to_tag}" if to_tag else ""
        lines = [
            f"{method} sip:{destination}@127.0.0.1:{self._sbc[1]} SIP/2.0",
            f"Via: SIP/2.0/UDP {self._ip}:{self._port};branch={branch}",
            f"Max-Forwards: {max_forwards}",
            f"From: <sip:peer@{self._ip}:{self._port}>;tag={from_tag}",
            f"To: <sip:{destination}@127.0.0.1:{self._sbc[1]}>{tagged_to}",
            f"Call-ID: {call_id}",
            f"CSeq: {cseq} {method}",
            f"Contact: <sip:peer@{self._ip}:{self._port}>",
            *extra_headers,
        ]
        if body:
            lines.append("Content-Type: application/sdp")
        return "\r\n".join([*lines, f"Content-Length: {len(body)}"]) + "\r\n\r\n" + body


def _confirm_ingress_call(caller: _RawSipPeer, dialog: _InboundDialog) -> None:
    cseq, _ = _sip_cseq(dialog.invite)
    dialog.final = caller.response("INVITE", dialog.call_id, 200, cseq=cseq).text
    caller.ack(dialog)


def _finish_ingress_call(caller: _RawSipPeer, dialog: _InboundDialog, *, cseq: int = 2) -> None:
    caller.bye(dialog, cseq=cseq)
    caller.response("BYE", dialog.call_id, 200, cseq=cseq)


def _send_throttled_invite(caller: _RawSipPeer) -> None:
    dialog = caller.invite()
    response = caller.response("INVITE", dialog.call_id).text
    assert _sip_status(response) == 503, response
    assert _header_value(response, "Retry-After") == "7", response
    dialog.final = response
    caller.ack(dialog)


@pytest.mark.parametrize("sbc_engine", [_ISOLATION_SETTINGS], indirect=True, scope="function", ids=["source-limits"])
def test_b2bua_ingress_normal_call_during_burst(sbc_engine, ports, render_scenario, run_sipp_callee):
    callee = render_scenario("callee_delayed_200.xml.j2", scenario_name="source_isolation", answer_delay_ms=1500)
    with (
        closing(_RawSipPeer(ports.sbc_port, local_ip="127.0.0.2")) as burst,
        closing(_RawSipPeer(ports.sbc_port, local_ip="127.0.0.3")) as normal,
        run_sipp_callee(callee, calls=2),
    ):
        first = burst.invite()
        _confirm_ingress_call(burst, first)
        _finish_ingress_call(burst, first)
        _send_throttled_invite(burst)

        before = burst.invite()
        normal_call = normal.invite()
        normal.response("INVITE", normal_call.call_id, 180)
        during = burst.invite()
        burst.assert_no_response(before.call_id)
        burst.assert_no_response(during.call_id)
        _confirm_ingress_call(normal, normal_call)
        during_teardown = burst.invite()
        _finish_ingress_call(normal, normal_call)
        burst.assert_no_response(during_teardown.call_id)

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize("sbc_engine", [_ISOLATION_SETTINGS], indirect=True, scope="function", ids=["source-limits"])
def test_b2bua_ingress_established_call_survives_throttling(sbc_engine, ports, render_scenario, run_sipp_callee):
    callee = render_scenario("callee.xml.j2", scenario_name="dialog_isolation", timed_probes=[])
    with closing(_RawSipPeer(ports.sbc_port)) as caller, run_sipp_callee(callee, calls=1):
        original = caller.invite()
        _confirm_ingress_call(caller, original)
        _send_throttled_invite(caller)
        dropped = caller.invite()
        caller.assert_no_response(dropped.call_id)

        reinvite = caller.reinvite(original, cseq=2)
        _confirm_ingress_call(caller, reinvite)
        _finish_ingress_call(caller, original, cseq=3)

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize("sbc_engine", [_ISOLATION_SETTINGS], indirect=True, scope="function", ids=["source-limits"])
def test_b2bua_ingress_register_throttling_isolated_from_invite(
    sbc_engine, registered_user, render_scenario, run_sipp_register, run_sipp_pair, tmp_path
):
    registration = {
        "username": registered_user.username,
        "realm": registered_user.realm,
        "expires": 60,
    }
    register = render_scenario(
        "register.xml.j2",
        scenario_name="register_admitted",
        filename="register-admitted.xml",
        password=registered_user.password,
        expected_status=200,
        **registration,
    )
    run_sipp_register(register)

    burst = render_scenario(
        "register.xml.j2", scenario_name="register_burst", filename="register-burst.xml", retry_after_s=7, **registration,
    )
    action_log = tmp_path / "register-burst.log"
    run_sipp_register(burst, calls=3, rate=20, action_log=action_log)
    assert _ingress_outcomes(action_log) == {"503 Retry-After 7": 1, "timeout": 2}
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()

    caller = render_scenario("caller.xml.j2", scenario_name="method_isolation", holds_ms=[])
    callee = render_scenario("callee.xml.j2", scenario_name="method_isolation", timed_probes=[])
    run_sipp_pair(caller, callee, trace=True)
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize(
    "sbc_engine", [_RETRANSMISSION_SETTINGS], indirect=True, scope="function", ids=["two-invite-tokens"]
)
def test_b2bua_ingress_admitted_udp_invite_retransmission(sbc_engine, ports, render_scenario, run_sipp_callee):
    callee = render_scenario("callee_delayed_200.xml.j2", scenario_name="udp_retransmission", answer_delay_ms=1500)
    with closing(_RawSipPeer(ports.sbc_port)) as caller, run_sipp_callee(callee, calls=2):
        original = caller.invite()
        ringing = caller.response("INVITE", original.call_id, 180).text
        caller.send(original.invite)
        repeated = caller.response("INVITE", original.call_id, 180).text
        assert repeated == ringing
        _confirm_ingress_call(caller, original)
        _finish_ingress_call(caller, original)

        fresh = caller.invite()
        _confirm_ingress_call(caller, fresh)
        _finish_ingress_call(caller, fresh)

    trace = callee.with_suffix(".messages.log").read_text()
    invites = re.findall(r"^INVITE sip:[^\n]+ SIP/2\.0\n(.*?)(?=\n\n)", trace, re.MULTILINE | re.DOTALL)
    transactions = set()
    for invite in invites:
        branch = re.search(r"branch=([^;\s]+)", _header_value(invite, "Via"), re.IGNORECASE)
        assert branch is not None, f"missing Via branch in outbound INVITE:\n{invite}"
        transactions.add((_header_value(invite, "Call-ID"), branch.group(1), _sip_cseq(invite)))
    assert len(transactions) == 2, f"expected two outbound INVITE transactions, got {transactions}\n{trace}"
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@dataclass
class _B2buaCall:
    incoming: _InboundDialog
    outgoing_invite: _SipDatagram
    outgoing_progress: str

    @property
    def outgoing_call_id(self) -> str:
        return _header_value(self.outgoing_invite.text, "Call-ID")

    @property
    def caller_facing_replaces(self) -> str:
        return f"{self.incoming.call_id};to-tag={self.incoming.to_tag};from-tag={self.incoming.from_tag}"

    @property
    def caller_dialog_replaces_for_peer(self) -> str:
        return f"{self.incoming.call_id};to-tag={self.incoming.from_tag};from-tag={self.incoming.to_tag}"

    @property
    def callee_facing_replaces(self) -> str:
        return (
            f"{self.outgoing_call_id};to-tag={_sip_tag(self.outgoing_progress, 'To')};"
            f"from-tag={_sip_tag(self.outgoing_invite.text, 'From')}"
        )

    @property
    def callee_dialog_replaces_for_sbc(self) -> str:
        return (
            f"{self.outgoing_call_id};to-tag={_sip_tag(self.outgoing_invite.text, 'From')};"
            f"from-tag={_sip_tag(self.outgoing_progress, 'To')}"
        )


def _start_raw_call(
    caller: _RawSipPeer, callee: _RawSipPeer, *, confirm: bool, destination: str = "service"
) -> _B2buaCall:
    incoming = caller.invite(destination=destination)
    outgoing = callee.request("INVITE")
    assert _header_value(outgoing.text, "Call-ID") != incoming.call_id
    assert _sip_cseq(outgoing.text)[1] == "INVITE"

    outgoing_tag = f"callee-{uuid.uuid4().hex[:10]}"
    outgoing_progress = callee.reply(outgoing, 180, to_tag=outgoing_tag)
    incoming.provisional = caller.response("INVITE", incoming.call_id, 180).text
    assert _sip_tag(incoming.provisional, "From") == incoming.from_tag

    call = _B2buaCall(incoming, outgoing, outgoing_progress)
    if confirm:
        callee.reply(outgoing, 200, to_tag=outgoing_tag, body=_raw_sdp(42000))
        outgoing_ack = callee.request("ACK", call.outgoing_call_id)
        assert _sip_cseq(outgoing_ack.text) == (_sip_cseq(outgoing.text)[0], "ACK")
        incoming.final = caller.response("INVITE", incoming.call_id, 200).text
        caller.ack(incoming)
    return call


def _answer_failover_attempt(caller: _RawSipPeer, callee: _RawSipPeer, incoming: _InboundDialog) -> _SipDatagram:
    outbound = callee.request("INVITE")
    callee.reply(outbound, 200, to_tag=f"callee-{uuid.uuid4().hex[:10]}", body=_raw_sdp(42000))
    callee.request("ACK", _header_value(outbound.text, "Call-ID"))
    incoming.final = caller.response("INVITE", incoming.call_id, 200).text
    caller.ack(incoming)
    return outbound


@pytest.mark.parametrize(
    ("sbc_engine", "after_teardown"),
    [
        pytest.param({}, False, id="successor-active"),
        pytest.param({"logging": {"level": "trace"}}, True, id="successor-ended"),
    ],
    indirect=["sbc_engine"],
)
def test_b2bua_target_timeout_fails_over_to_next_target(sbc_engine, ports, after_teardown):
    caller = _RawSipPeer(ports.sbc_port)
    silent_first_target = _RawSipPeer(ports.sbc_port, ports.raw_silent_target_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        started = time.monotonic()
        incoming = caller.invite(destination="failover-raw-timeout")
        first_outbound = silent_first_target.request("INVITE")
        first_call_id = _header_value(first_outbound.text, "Call-ID")
        outbound = _answer_failover_attempt(caller, callee, incoming)
        successor_call_id = _header_value(outbound.text, "Call-ID")
        assert first_call_id != successor_call_id
        assert time.monotonic() - started >= 0.25
        # The 300 ms route deadline precedes PJSIP's first 500 ms UDP retransmission.
        silent_first_target.assert_no_request("INVITE", first_call_id, timeout_s=1.0)
        if after_teardown:
            _end_call_from_caller(caller, callee, incoming, successor_call_id)
            assert _wait_for_log(sbc_engine, f"[{incoming.call_id}] CallSession destroyed", 0), sbc_engine.log_tail()

        first_tag = f"late-{uuid.uuid4().hex[:10]}"
        silent_first_target.reply(first_outbound, 200, to_tag=first_tag, body=_raw_sdp(42000))
        ack = silent_first_target.request("ACK", first_call_id)
        bye = silent_first_target.request("BYE", first_call_id)
        assert _sip_cseq(ack.text) == (_sip_cseq(first_outbound.text)[0], "ACK")
        assert _sip_tag(ack.text, "To") == _sip_tag(bye.text, "To") == first_tag
        silent_first_target.reply(bye, 200)

        if not after_teardown:
            caller.assert_no_request("BYE", incoming.call_id)
            callee.assert_no_request("BYE", successor_call_id)
            _end_call_from_caller(caller, callee, incoming, successor_call_id)
    finally:
        caller.close()
        silent_first_target.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def test_b2bua_target_408_fails_over_to_next_target(sbc_engine, ports):
    caller = _RawSipPeer(ports.sbc_port)
    first_target = _RawSipPeer(ports.sbc_port, ports.first_target_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        incoming = caller.invite(destination="failover-408", max_forwards=7)
        first_outbound = first_target.request("INVITE")
        assert _header_value(first_outbound.text, "Max-Forwards") == "6"
        first_target.reply(first_outbound, 408, to_tag=f"timeout-{uuid.uuid4().hex[:10]}")
        outbound = _answer_failover_attempt(caller, callee, incoming)
        assert _header_value(outbound.text, "Max-Forwards") == "6"
        _end_call_from_caller(caller, callee, incoming, _header_value(outbound.text, "Call-ID"))
    finally:
        caller.close()
        first_target.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.requires_stub
def test_b2bua_reports_final_target_failure(sbc_engine, ports, routes_stub_server):
    if sbc_engine.process is None:
        pytest.skip("requires termination events from the control-plane stub")

    caller = _RawSipPeer(ports.sbc_port)
    first_target = _RawSipPeer(ports.sbc_port, ports.first_target_port)
    second_target = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        incoming = caller.invite(destination="failover-503")
        first_outbound = first_target.request("INVITE")
        first_target.reply(first_outbound, 503, to_tag="first-target")
        first_target.request("ACK", _header_value(first_outbound.text, "Call-ID"))

        second_outbound = second_target.request("INVITE")
        second_target.reply(second_outbound, 486, to_tag="second-target")
        incoming.final = caller.final_response("INVITE", incoming.call_id).text
        caller.ack(incoming)
        assert _sip_status(incoming.final) == 486, incoming.final

        terminated = routes_stub_server.wait_for_call_terminated(incoming.call_id)
        assert terminated["status"] == "Failed", terminated
        assert terminated["failure_reason"] == "callee rejected the call with 486", terminated
    finally:
        caller.close()
        first_target.close()
        second_target.close()


@pytest.mark.parametrize("status", [408, 503, 500, 502, 504])
def test_b2bua_sipp_final_target_failure_fails_over(
    sbc_engine, render_scenario, run_sipp_failover, status
):
    destination = f"failover-{status}"
    caller_xml = render_scenario(
        "caller.xml.j2", scenario_name=f"{destination}-caller", destination=destination, holds_ms=[100]
    )
    first_target_xml = render_scenario(
        "failover_uas.xml.j2", scenario_name=f"{destination}-first", status=status
    )
    second_target_xml = render_scenario("callee.xml.j2", scenario_name=f"{destination}-second")

    run_sipp_failover(caller_xml, first_target_xml, second_target_xml)

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize("engine_command_prefix", [True], indirect=True, ids=["udp-send-error"])
@pytest.mark.parametrize("sbc_engine", [{"logging": {"pjsip_level": "3"}}], indirect=True)
def test_b2bua_sipp_transport_failure_fails_over(sbc_engine, ports, render_scenario, run_sipp_pair):
    destination = "failover-transport"
    caller_xml = render_scenario(
        "caller.xml.j2",
        scenario_name=f"{destination}-caller",
        destination=destination,
        holds_ms=[100],
        answer_timeout_ms=2500,
    )
    second_target_xml = render_scenario("callee.xml.j2", scenario_name=f"{destination}-second")

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as first_target:
        first_target.bind((ports.local_ip, ports.transport_failure_target_port))
        run_sipp_pair(caller_xml, second_target_xml)

    failure = _wait_for_log(sbc_engine, "(INJECTED)", sbc_engine.log_start)
    assert failure is not None, sbc_engine.log_tail()
    assert "INVITE sip:failover-transport@" in failure, failure
    assert f"sin_port=htons({ports.transport_failure_target_port})" in failure, failure
    assert "EACCES" in failure, failure
    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize(
    ("engine_command_prefix", "expected_reason"),
    [
        pytest.param(
            "retransmission-exhausted", "callee transport failure (cause 503)", id="async-transport-error"
        ),
        pytest.param(False, "callee rejected the call with 503", id="received-503"),
    ],
    indirect=["engine_command_prefix"],
)
@pytest.mark.requires_stub
def test_b2bua_exhausted_outbound_invite_503(
    sbc_engine, ports, routes_stub_server, engine_command_prefix, expected_reason
):
    if sbc_engine.process is None:
        pytest.skip("requires termination events from the control-plane stub")

    caller = _RawSipPeer(ports.sbc_port)
    callee = _RawSipPeer(ports.sbc_port, ports.transport_failure_target_port)
    try:
        incoming = caller.invite(destination="transport-exhausted")
        outbound = callee.request("INVITE")
        if not engine_command_prefix:
            callee.reply(outbound, 503, to_tag="unavailable")

        incoming.final = caller.final_response("INVITE", incoming.call_id).text
        caller.ack(incoming)
        assert _sip_status(incoming.final) == 503, incoming.final

        terminated = routes_stub_server.wait_for_call_terminated(incoming.call_id)
        assert terminated["status"] == "Failed", terminated
        assert terminated["failure_reason"] == expected_reason, terminated
    finally:
        caller.close()
        callee.close()

    if engine_command_prefix:
        failure = _wait_for_log(sbc_engine, "(INJECTED)", sbc_engine.log_start)
        assert failure is not None, sbc_engine.log_tail()
        assert "INVITE sip:transport-exhausted@" in failure, failure
        assert f"sin_port=htons({ports.transport_failure_target_port})" in failure, failure
        assert "EACCES" in failure, failure


# Each fault is injected once per engine process.
@pytest.mark.parametrize(
    ("engine_command_prefix", "destination"),
    [("initial-send-failover", "failover-transport"), ("initial-send-exhausted", "transport-exhausted")],
    indirect=["engine_command_prefix"],
)
@pytest.mark.requires_stub
def test_b2bua_synchronous_invite_send_error(sbc_engine, ports, routes_stub_server, destination):
    caller = _RawSipPeer(ports.sbc_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        incoming = caller.invite(destination=destination)
        if destination == "failover-transport":
            outbound = callee.request("INVITE")
            callee.reply(outbound, 200, to_tag="successor", body=_raw_sdp(42000))

        incoming.final = caller.final_response("INVITE", incoming.call_id).text
        caller.ack(incoming)

        if destination == "failover-transport":
            assert _sip_status(incoming.final) == 200, incoming.final
            outbound_id = _header_value(outbound.text, "Call-ID")
            callee.request("ACK", outbound_id)
            _end_call_from_caller(caller, callee, incoming, outbound_id)
        else:
            assert _sip_status(incoming.final) == 503, incoming.final
            terminated = routes_stub_server.wait_for_call_terminated(incoming.call_id)
            assert terminated["status"] == "Failed", terminated
            assert terminated["failure_reason"] == "outbound INVITE send failed", terminated
    finally:
        caller.close()
        callee.close()

    failure = _wait_for_log(sbc_engine, "(INJECTED)", sbc_engine.log_start)
    assert failure is not None, sbc_engine.log_tail()
    assert f"INVITE sip:{destination}@" in failure, failure
    assert f"sin_port=htons({ports.transport_failure_target_port})" in failure, failure
    assert _wait_for_log(sbc_engine, "pjsip_inv_send_msg failed", sbc_engine.log_start), sbc_engine.log_tail()


def test_b2bua_sipp_target_timeout_fails_over(sbc_engine, ports, render_scenario, run_sipp_failover):
    caller_xml = render_scenario(
        "caller.xml.j2", scenario_name="failover-timeout-caller", destination="failover-timeout", holds_ms=[100]
    )
    first_target_xml = render_scenario("timeout_uas.xml.j2", scenario_name="failover-timeout-first")
    second_target_xml = render_scenario("callee.xml.j2", scenario_name="failover-timeout-second")

    run_sipp_failover(
        caller_xml, first_target_xml, second_target_xml, first_target_port=ports.sipp_silent_target_port
    )

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize(
    ("destination", "status", "send_progress"),
    [("failover-progress", 503, True), ("failover-486", 486, False)],
    ids=["progress-then-failure", "busy"],
)
def test_b2bua_sipp_terminal_target_failure_does_not_try_successor(
    sbc_engine, render_scenario, run_sipp_failover, destination, status, send_progress
):
    caller_xml = render_scenario(
        "caller.xml.j2",
        scenario_name=f"{destination}-caller",
        destination=destination,
        expected_status=status,
        require_progress=send_progress,
    )
    first_target_xml = render_scenario(
        "failover_uas.xml.j2",
        scenario_name=f"{destination}-first",
        status=status,
        send_progress=send_progress,
    )
    second_target_xml = render_scenario("idle_uas.xml.j2", scenario_name=f"{destination}-second")

    run_sipp_failover(caller_xml, first_target_xml, second_target_xml, expect_idle_successor=True)

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def test_b2bua_stale_target_deadline_does_not_end_replacement_attempt(sbc_engine, ports):
    caller = _RawSipPeer(ports.sbc_port)
    first_target = _RawSipPeer(ports.sbc_port, ports.first_target_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        incoming = caller.invite(destination="failover-stale")
        first_outbound = first_target.request("INVITE")
        first_target.reply(first_outbound, 408, to_tag=f"timeout-{uuid.uuid4().hex[:10]}")
        outbound = _answer_failover_attempt(caller, callee, incoming)
        time.sleep(0.4)
        caller.assert_no_request("BYE", incoming.call_id)
        callee.assert_no_request("BYE", _header_value(outbound.text, "Call-ID"))
        _end_call_from_caller(caller, callee, incoming, _header_value(outbound.text, "Call-ID"))
    finally:
        caller.close()
        first_target.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def test_b2bua_progress_before_target_deadline_prevents_failover(sbc_engine, ports):
    caller = _RawSipPeer(ports.sbc_port)
    first_target = _RawSipPeer(ports.sbc_port, ports.first_target_port)
    second_target = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        incoming = caller.invite(destination="failover-progress")
        first_outbound = first_target.request("INVITE")
        callee_tag = f"ringing-{uuid.uuid4().hex[:10]}"
        outgoing_call_id = _header_value(first_outbound.text, "Call-ID")
        first_target.reply(first_outbound, 180, to_tag=callee_tag)
        incoming.provisional = caller.response("INVITE", incoming.call_id, 180).text
        # Keep ringing beyond the first target's 300 ms deadline.
        second_target.assert_no_request("INVITE", timeout_s=0.5)
        first_target.assert_no_request("CANCEL", outgoing_call_id)
        first_target.reply(first_outbound, 200, to_tag=callee_tag, body=_raw_sdp(42000))
        incoming.final = caller.final_response("INVITE", incoming.call_id).text
        assert _sip_status(incoming.final) == 200, incoming.final
        first_target.request("ACK", outgoing_call_id)
        caller.ack(incoming)
        _end_call_from_caller(caller, first_target, incoming, outgoing_call_id)
    finally:
        caller.close()
        first_target.close()
        second_target.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def _accept_replacement(
    replacer: _RawSipPeer,
    target: _RawSipPeer,
    replacement: _InboundDialog,
    expected_replaces: str,
    expected_target_uri: str,
) -> _SipDatagram:
    outbound = target.request("INVITE")
    assert _header_value(outbound.text, "Call-ID") != replacement.call_id
    assert outbound.text.split(" ", 2)[1] == expected_target_uri
    assert _header_value(outbound.text, "Replaces") == expected_replaces
    assert "replaces" in _header_value(outbound.text, "Require").lower()
    target.reply(outbound, 200, to_tag=f"replacement-{uuid.uuid4().hex[:10]}", body=_raw_sdp(42002))
    ack = target.request("ACK", _header_value(outbound.text, "Call-ID"))
    assert _sip_cseq(ack.text) == (_sip_cseq(outbound.text)[0], "ACK")
    replacement.final = replacer.response("INVITE", replacement.call_id, 200).text
    replacer.ack(replacement)
    return outbound


def _end_call_from_caller(
    caller: _RawSipPeer,
    target: _RawSipPeer,
    incoming: _InboundDialog,
    outgoing_call_id: str,
) -> None:
    caller.bye(incoming)
    outbound_bye = target.request("BYE", outgoing_call_id)
    assert _sip_cseq(outbound_bye.text)[1] == "BYE"
    target.reply(outbound_bye, 200)
    response = caller.response("BYE", incoming.call_id, 200)
    assert _sip_cseq(response.text)[1] == "BYE"


def _answer_replacement_byes(
    caller: _RawSipPeer,
    callee: _RawSipPeer,
    old_call: _B2buaCall,
) -> None:
    caller_bye = caller.request("BYE", old_call.incoming.call_id)
    callee_bye = callee.request("BYE", old_call.outgoing_call_id)
    assert _sip_cseq(caller_bye.text)[1] == "BYE"
    assert _sip_cseq(callee_bye.text)[1] == "BYE"
    caller.reply(caller_bye, 200)
    callee.reply(callee_bye, 200)
    caller.assert_no_request("BYE", old_call.incoming.call_id)
    callee.assert_no_request("BYE", old_call.outgoing_call_id)


def test_b2bua_invite_replaces_confirmed_dialog_terminates_old_call_with_bye(sbc_engine, ports):
    caller = _RawSipPeer(ports.sbc_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        old_call = _start_raw_call(caller, callee, confirm=True)
        replacement = caller.invite(replaces=old_call.caller_facing_replaces)
        replacement_outbound = _accept_replacement(
            caller,
            callee,
            replacement,
            old_call.callee_facing_replaces,
            _header_value(old_call.outgoing_progress, "Contact").strip("<>"),
        )

        _answer_replacement_byes(caller, callee, old_call)
        _end_call_from_caller(
            caller,
            callee,
            replacement,
            _header_value(replacement_outbound.text, "Call-ID"),
        )
    finally:
        caller.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def test_b2bua_invite_replaces_destination_acceptance_ends_old_call_before_replacement_ack(sbc_engine, ports):
    """RFC 3891 lets the destination end its old dialog after accepting the
    replacement, before the incoming replacement INVITE has an ACK."""
    caller = _RawSipPeer(ports.sbc_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        old_call = _start_raw_call(caller, callee, confirm=True)
        replacement = caller.invite(replaces=old_call.caller_facing_replaces)
        outbound = callee.request("INVITE")
        assert _header_value(outbound.text, "Replaces") == old_call.callee_facing_replaces
        callee.reply(outbound, 200, to_tag=f"replacement-{uuid.uuid4().hex[:10]}", body=_raw_sdp(42002))
        callee.request("ACK", _header_value(outbound.text, "Call-ID"))
        replacement.final = caller.response("INVITE", replacement.call_id, 200).text

        # A compliant destination ends the dialog Replaces named; deliberately
        # do not ACK the replacement on its caller-facing leg.
        callee.bye_from_callee(old_call.outgoing_invite, old_call.outgoing_progress)

        caller_bye = caller.request("BYE", old_call.incoming.call_id)
        caller.reply(caller_bye, 200)
        callee.response("BYE", old_call.outgoing_call_id, 200)
        outbound_call_id = _header_value(outbound.text, "Call-ID")
        # Delay the ACK past the service route's 4-second outbound deadline.
        callee.assert_no_request("BYE", outbound_call_id, timeout_s=4.25)
        caller.ack(replacement)
        _end_call_from_caller(caller, callee, replacement, outbound_call_id)
    finally:
        caller.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def test_b2bua_invite_replaces_early_uac_dialog_forwards_replaces_and_cancels_old_invite(sbc_engine, ports):
    caller = _RawSipPeer(ports.sbc_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        old_call = _start_raw_call(caller, callee, confirm=False)
        replacement = caller.invite(replaces=old_call.callee_dialog_replaces_for_sbc, early_only=True)
        replacement_outbound = _accept_replacement(
            caller,
            caller,
            replacement,
            f"{old_call.caller_dialog_replaces_for_peer};early-only",
            _header_value(old_call.incoming.invite, "Contact").strip("<>"),
        )

        cancel = callee.request("CANCEL", old_call.outgoing_call_id)
        assert _sip_cseq(cancel.text) == (_sip_cseq(old_call.outgoing_invite.text)[0], "CANCEL")
        callee.reply(cancel, 200)
        callee.reply(
            old_call.outgoing_invite,
            487,
            to_tag=_sip_tag(old_call.outgoing_progress, "To"),
        )
        old_ack = callee.request("ACK", old_call.outgoing_call_id)
        assert _sip_cseq(old_ack.text) == (_sip_cseq(old_call.outgoing_invite.text)[0], "ACK")
        old_call.incoming.final = caller.response("INVITE", old_call.incoming.call_id, 487).text
        caller.ack(old_call.incoming)
        callee.assert_no_request("CANCEL", old_call.outgoing_call_id)

        _end_call_from_caller(
            caller,
            caller,
            replacement,
            _header_value(replacement_outbound.text, "Call-ID"),
        )
    finally:
        caller.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def test_b2bua_invite_replaces_early_uas_dialog_is_rejected_and_original_completes(sbc_engine, ports):
    caller = _RawSipPeer(ports.sbc_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        old_call = _start_raw_call(caller, callee, confirm=False)
        replacement = caller.invite(replaces=old_call.caller_facing_replaces)
        replacement.final = caller.response("INVITE", replacement.call_id, 481).text
        caller.ack(replacement)
        callee.assert_no_request("INVITE")
        callee.assert_no_request("CANCEL", old_call.outgoing_call_id)

        caller.cancel(old_call.incoming)
        cancel_response = caller.response("CANCEL", old_call.incoming.call_id, 200)
        assert _sip_cseq(cancel_response.text)[1] == "CANCEL"
        outbound_cancel = callee.request("CANCEL", old_call.outgoing_call_id)
        callee.reply(outbound_cancel, 200)
        callee.reply(
            old_call.outgoing_invite,
            487,
            to_tag=_sip_tag(old_call.outgoing_progress, "To"),
        )
        callee.request("ACK", old_call.outgoing_call_id)
        old_call.incoming.final = caller.response("INVITE", old_call.incoming.call_id, 487).text
        caller.ack(old_call.incoming)
    finally:
        caller.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


@pytest.mark.parametrize("rejection_status", [486, 481], ids=["busy", "dialog-does-not-exist"])
def test_b2bua_rejected_invite_replaces_preserves_confirmed_old_call(sbc_engine, ports, rejection_status):
    caller = _RawSipPeer(ports.sbc_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        old_call = _start_raw_call(caller, callee, confirm=True)
        replacement = caller.invite(replaces=old_call.caller_facing_replaces)
        outbound = callee.request("INVITE")
        assert _header_value(outbound.text, "Replaces") == old_call.callee_facing_replaces
        callee.reply(outbound, rejection_status, to_tag=f"reject-{uuid.uuid4().hex[:10]}")
        callee.request("ACK", _header_value(outbound.text, "Call-ID"))
        replacement.final = caller.response("INVITE", replacement.call_id, rejection_status).text
        caller.ack(replacement)

        caller.assert_no_request("BYE", old_call.incoming.call_id)
        callee.assert_no_request("BYE", old_call.outgoing_call_id)
        caller.assert_no_request("CANCEL", old_call.incoming.call_id)
        callee.assert_no_request("CANCEL", old_call.outgoing_call_id)
        _end_call_from_caller(caller, callee, old_call.incoming, old_call.outgoing_call_id)
    finally:
        caller.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def test_b2bua_invite_replaces_early_only_rejects_confirmed_dialog(sbc_engine, ports):
    caller = _RawSipPeer(ports.sbc_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        old_call = _start_raw_call(caller, callee, confirm=True)
        replacement = caller.invite(replaces=old_call.caller_facing_replaces, early_only=True)
        replacement.final = caller.response("INVITE", replacement.call_id, 486).text
        assert ";early-only" in _header_value(replacement.invite, "Replaces")
        caller.ack(replacement)

        callee.assert_no_request("INVITE")
        caller.assert_no_request("BYE", old_call.incoming.call_id)
        callee.assert_no_request("BYE", old_call.outgoing_call_id)
        callee.assert_no_request("CANCEL", old_call.outgoing_call_id)
        _end_call_from_caller(caller, callee, old_call.incoming, old_call.outgoing_call_id)
    finally:
        caller.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


def test_b2bua_invite_replaces_cancel_200_race_acks_then_byes_old_dialog(sbc_engine, ports):
    caller = _RawSipPeer(ports.sbc_port)
    callee = _RawSipPeer(ports.sbc_port, ports.callee_port)
    try:
        old_call = _start_raw_call(caller, callee, confirm=False)
        replacement = caller.invite(replaces=old_call.callee_dialog_replaces_for_sbc, early_only=True)
        replacement_outbound = _accept_replacement(
            caller,
            caller,
            replacement,
            f"{old_call.caller_dialog_replaces_for_peer};early-only",
            _header_value(old_call.incoming.invite, "Contact").strip("<>"),
        )

        cancel = callee.request("CANCEL", old_call.outgoing_call_id)
        assert _sip_cseq(cancel.text)[1] == "CANCEL"
        callee.reply(
            old_call.outgoing_invite,
            200,
            to_tag=_sip_tag(old_call.outgoing_progress, "To"),
            body=_raw_sdp(42000),
        )
        old_ack = callee.request("ACK", old_call.outgoing_call_id)
        old_bye = callee.request("BYE", old_call.outgoing_call_id)
        assert _sip_cseq(old_ack.text)[1] == "ACK"
        assert _sip_cseq(old_bye.text)[1] == "BYE"
        callee.reply(cancel, 200)
        callee.reply(old_bye, 200)

        old_call.incoming.final = caller.response("INVITE", old_call.incoming.call_id, 487).text
        caller.ack(old_call.incoming)
        callee.assert_no_request("BYE", old_call.outgoing_call_id)
        callee.assert_no_request("CANCEL", old_call.outgoing_call_id)
        _end_call_from_caller(
            caller,
            caller,
            replacement,
            _header_value(replacement_outbound.text, "Call-ID"),
        )
    finally:
        caller.close()
        callee.close()

    assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()


class _RawUas:
    """UDP callee that answers every INVITE with `status` (a 200 carries SDP) and every BYE with 200."""

    def __init__(self, port: int, status: int = 200) -> None:
        self._status = status
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.bind(("127.0.0.1", port))
        self._sock.settimeout(0.2)
        self._stop = threading.Event()
        self._dialogs_closed = threading.Event()
        self._dialogs_closed.set()
        self._thread = threading.Thread(target=self._serve, daemon=True)
        self._thread.start()

    def wait_for_dialogs_closed(self, timeout_s: float = 5.0) -> bool:
        return self._dialogs_closed.wait(timeout_s)

    def stop(self) -> None:
        self._stop.set()
        self._thread.join(timeout=2)
        self._sock.close()

    def _serve(self) -> None:
        active_calls = set()
        while not self._stop.is_set():
            try:
                data, peer = self._sock.recvfrom(65535)
            except OSError:
                continue
            request = data.decode(errors="replace")
            method = request.split(" ", 1)[0]
            if method == "INVITE":
                if self._status == 200:
                    active_calls.add(_header_value(request, "Call-ID"))
                    self._dialogs_closed.clear()
                self._sock.sendto(self._reply(request, self._status), peer)
            elif method == "BYE":
                self._sock.sendto(self._reply(request, 200), peer)
                active_calls.discard(_header_value(request, "Call-ID"))
                if not active_calls:
                    self._dialogs_closed.set()

    def _reply(self, request: str, status: int) -> bytes:
        to_line = _header_line(request, "To")
        if ";tag=" not in to_line:
            to_line += f";tag=uas{uuid.uuid4().hex[:8]}"
        port = self._sock.getsockname()[1]
        lines = [
            f"SIP/2.0 {status} {'OK' if status == 200 else 'Rejected'}",
            *(via.rstrip() for via in re.findall(r"^Via:.*$", request, re.MULTILINE | re.IGNORECASE)),
            _header_line(request, "From"),
            to_line,
            _header_line(request, "Call-ID"),
            _header_line(request, "CSeq"),
            f"Contact: <sip:uas@127.0.0.1:{port}>",
        ]
        body = _raw_sdp(42000) if status == 200 and request.startswith("INVITE") else ""
        if body:
            lines.append("Content-Type: application/sdp")
        return ("\r\n".join([*lines, f"Content-Length: {len(body)}"]) + "\r\n\r\n" + body).encode()


class _RawCaller:
    """One hand-built UDP call towards the SBC, so a test can script the exact dialog a peer like CUCM sends."""

    def __init__(self, sbc_port: int) -> None:
        self.call_id = f"raw-{uuid.uuid4().hex[:10]}@127.0.0.1"
        self.relay_port = 0
        self._sbc = ("127.0.0.1", sbc_port)
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.bind(("127.0.0.1", 0))
        self._sock.settimeout(5)
        self._port = self._sock.getsockname()[1]
        self._tag = f"raw{self._port}"
        self._to_tag = ""
        self._cseq = 0
        self._branch = ""

    def close(self) -> None:
        self._sock.close()

    def _request(self, method: str, *, body: str = "", bump_cseq: bool = True, new_branch: bool = True) -> None:
        if bump_cseq:
            self._cseq += 1
        if new_branch:
            self._branch = f"z9hG4bK{uuid.uuid4().hex[:12]}"
        to_tag = f";tag={self._to_tag}" if self._to_tag else ""
        lines = [
            f"{method} sip:service@127.0.0.1:{self._sbc[1]} SIP/2.0",
            f"Via: SIP/2.0/UDP 127.0.0.1:{self._port};branch={self._branch}",
            "Max-Forwards: 70",
            f"From: <sip:raw@127.0.0.1:{self._port}>;tag={self._tag}",
            f"To: <sip:service@127.0.0.1:{self._sbc[1]}>{to_tag}",
            f"Call-ID: {self.call_id}",
            f"CSeq: {self._cseq} {method}",
            f"Contact: <sip:raw@127.0.0.1:{self._port}>",
        ]
        if body:
            lines.append("Content-Type: application/sdp")
        message = "\r\n".join([*lines, f"Content-Length: {len(body)}"]) + "\r\n\r\n" + body
        self._sock.sendto(message.encode(), self._sbc)

    def _final(self, method: str) -> str:
        while True:
            text = self._sock.recvfrom(65535)[0].decode(errors="replace")
            status = re.match(r"SIP/2\.0 (\d+)", text)
            if status and int(status.group(1)) >= 200 and re.search(rf"^CSeq: \d+ {method}", text, re.MULTILINE):
                tag = re.search(r"^To:.*;tag=([^;>\r\n]+)", text, re.MULTILINE)
                self._to_tag = tag.group(1) if tag else self._to_tag
                return text

    def invite(self, rtp_port: int) -> str:
        """Sends the INVITE and ACKs the final response; returns it."""
        self._request("INVITE", body=_raw_sdp(rtp_port))
        response = self._final("INVITE")
        if response.startswith("SIP/2.0 200"):
            self.relay_port = int(re.search(r"^m=audio (\d+)", response, re.MULTILINE).group(1))
            self._request("ACK", bump_cseq=False)
        else:
            self._request("ACK", bump_cseq=False, new_branch=False)
        return response

    def reinvite_offerless_answering(self, rtp_port: int) -> None:
        """An offerless re-INVITE whose ACK answers the SBC's offer with media at `rtp_port` on the SBC itself."""
        self._request("INVITE")
        assert self._final("INVITE").startswith("SIP/2.0 200")
        self._request("ACK", body=_raw_sdp(rtp_port), bump_cseq=False)

    def bye(self) -> None:
        try:
            self._request("BYE")
            self._final("BYE")
        except OSError:
            pass


def _wait_for_log(engine, needle: str, start: int, timeout_s: float = 5.0) -> str | None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        for line in engine.log_lines[start:]:
            if needle in line:
                return line
        time.sleep(0.05)
    return None


@dataclass(frozen=True)
class _TransferChain:
    log_start: int
    first_call_id: str
    second_call_id: str


def _run_transfer_chain(sbc_engine, ports) -> _TransferChain:
    """Drive CUCM's two-call media handoff through the SBC."""
    log_start = len(sbc_engine.log_lines)
    uas = _RawUas(ports.callee_port)
    first, second = _RawCaller(ports.sbc_port), _RawCaller(ports.sbc_port)
    try:
        assert first.invite(41000).startswith("SIP/2.0 200")
        assert second.invite(41002).startswith("SIP/2.0 200")
        first.reinvite_offerless_answering(second.relay_port)
        second.reinvite_offerless_answering(first.relay_port)
    finally:
        first.bye()
        second.bye()
        first.close()
        second.close()
        dialogs_closed = uas.wait_for_dialogs_closed()
        uas.stop()

    assert dialogs_closed, f"callee did not receive BYE for both dialogs:\n{sbc_engine.log_tail()}"
    return _TransferChain(log_start, first.call_id, second.call_id)


def _has_peer_update(events, call_id: str, peer_call_id: str) -> bool:
    return any(
        event.get("type") == "call_updated"
        and event.get("call_updated", {}).get("sip_call_id") == call_id
        and event.get("call_updated", {}).get("media_peer_call_id") == peer_call_id
        for event in events
    )


def _has_persisted_peer(rows, call_id: str, peer_call_id: str) -> bool:
    return any(row["sipCallId"] == call_id and row.get("mediaPeerCallId") == peer_call_id for row in rows)


@pytest.mark.requires_stub
def test_b2bua_transfer_chain_logged_and_reported_to_stub(sbc_engine, ports, routes_stub_server):
    event_start = routes_stub_server.event_count()
    transfer = _run_transfer_chain(sbc_engine, ports)
    first_line = _wait_for_log(
        sbc_engine,
        f"[{transfer.first_call_id}] media chain: caller leg now relayed through call [{transfer.second_call_id}]",
        transfer.log_start,
    )
    second_line = _wait_for_log(
        sbc_engine,
        f"[{transfer.second_call_id}] media chain: caller leg now relayed through call [{transfer.first_call_id}]",
        transfer.log_start,
    )
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        events = routes_stub_server.events_since(event_start)
        if _has_peer_update(events, transfer.first_call_id, transfer.second_call_id) and _has_peer_update(
            events, transfer.second_call_id, transfer.first_call_id
        ):
            break
        time.sleep(0.05)

    assert first_line is not None, f"no media-chain log for the first call:\n{sbc_engine.log_tail()}"
    assert second_line is not None, f"no media-chain log for the second call:\n{sbc_engine.log_tail()}"
    assert _has_peer_update(events, transfer.first_call_id, transfer.second_call_id), (
        "engine did not report the first call's media peer"
    )
    assert _has_peer_update(events, transfer.second_call_id, transfer.first_call_id), (
        "engine did not report the second call's media peer"
    )
    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"


@pytest.mark.requires_backend
def test_b2bua_transfer_chain_persisted_by_backend(sbc_engine, ports, request):
    transfer = _run_transfer_chain(sbc_engine, ports)
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        status, raw = fetch_control_plane_calls(request.config.getoption("--live-backend-url"))
        rows = json.loads(raw)["data"]["rows"] if status == 200 else []
        if _has_persisted_peer(rows, transfer.first_call_id, transfer.second_call_id) and _has_persisted_peer(
            rows, transfer.second_call_id, transfer.first_call_id
        ):
            break
        time.sleep(0.05)
    else:
        pytest.fail("backend did not persist reciprocal media peers")

    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"


def test_b2bua_callee_rejection_logged(sbc_engine, ports):
    """A callee that rejects the INVITE is relayed to the caller, and the engine log says why setup failed."""
    if sbc_engine.process is None:
        pytest.skip("asserts on the log of the engine this suite spawned")
    start = len(sbc_engine.log_lines)
    uas = _RawUas(ports.callee_port, status=404)
    caller = _RawCaller(ports.sbc_port)
    try:
        response = caller.invite(41010)
        line = _wait_for_log(
            sbc_engine,
            f"[{caller.call_id}] setup failed: callee rejected the call with 404"
            f" (towards sip:service@127.0.0.1:{ports.callee_port})",
            start,
        )
    finally:
        caller.close()
        uas.stop()

    assert response.startswith("SIP/2.0 404"), f"caller was not told about the rejection:\n{response}"
    assert line is not None, f"no setup-failure log:\n{sbc_engine.log_tail()}"
    assert not sbc_engine.has_error_logs(), f"engine logged an error during the call:\n{sbc_engine.log_tail()}"


def _sdp_rtp_endpoint(message: str) -> tuple[str, int]:
    address = re.search(r"^c=IN IP4 (\S+)", message, re.MULTILINE)
    port = re.search(r"^m=audio (\d+) RTP/AVP\b", message, re.MULTILINE)
    assert address and port, message
    return address[1], int(port[1])


@pytest.mark.parametrize(
    "scenario", ["source-validation", "inactive-resume", "reinvite-ip", "update-ip", "reinvite-codec", "update-codec"]
)
def test_b2bua_rtp_source_latching(sipp_binary, sbc_engine, ports, render_scenario, tmp_path, scenario):
    with ExitStack() as stack:
        caller = _RawSipPeer(ports.sbc_port)
        stack.callback(caller.close)

        rtp_sockets = []

        def bind_rtp(ip=ports.local_ip, port=0):
            sock = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
            sock.bind((ip, port))
            sock.settimeout(2)
            rtp_sockets.append(sock)
            return sock

        caller_rtp = bind_rtp()
        callee_rtp = bind_rtp()
        caller_port = caller_rtp.getsockname()[1]
        callee_xml = render_scenario(
            "callee.xml.j2", scenario_name=scenario, rtp_sink_port=callee_rtp.getsockname()[1], timed_probes=[]
        )
        sipp_trace = tmp_path / "callee-messages.log"
        sipp = start_sipp(
            sipp_binary, callee_xml, None, ports.local_ip, ports.callee_port, ports.callee_media_port, sipp_trace
        )
        stack.callback(stop_sipp, sipp)
        time.sleep(1)  # Match the SIPp pair fixture's listener startup delay.
        if sipp.poll() is not None:
            output, _ = sipp.communicate()
            pytest.fail(f"callee SIPp exited early ({sipp.returncode}):\n{output}")

        dialog = caller.invite(body=_raw_sdp(caller_port, ip=ports.local_ip))
        dialog.final = caller.response("INVITE", dialog.call_id, 200).text
        caller.ack(dialog)
        leg_a = _sdp_rtp_endpoint(dialog.final)
        leg_b = _sdp_rtp_endpoint(sipp_trace.read_text())
        assert leg_a != leg_b

        sequence = 0
        ssrc = uuid.uuid4().int & 0xFFFFFFFF

        def probe(sender, ingress, *, payload_type=0):
            nonlocal sequence
            sequence += 1
            packet = struct.pack("!BBHII", 0x80, payload_type, sequence, sequence * 160, ssrc)
            packet += bytes([sequence]) * 160
            assert sender.sendto(packet, ingress) == len(packet)
            return packet

        def assert_no_relay(label):
            readable, _, _ = select.select(rtp_sockets, [], [], 0.25)
            assert not readable, f"{label}: unexpected RTP at {[sock.getsockname() for sock in readable]}"

        def reject(label, sender, ingress, *, payload_type=0):
            probe(sender, ingress, payload_type=payload_type)
            assert_no_relay(label)

        def relay(label, sender, ingress, egress, receiver):
            packet = probe(sender, ingress)
            assert receiver.recvfrom(2048) == (packet, egress), label

        def exchange(label, caller_source, caller_sink):
            relay(f"{label} caller to callee", caller_source, leg_a, leg_b, callee_rtp)
            relay(f"{label} callee to caller", callee_rtp, leg_b, leg_a, caller_sink)

        def renegotiate(method, cseq, *, ip=ports.local_ip, direction="sendrecv"):
            offer = _raw_sdp(caller_port, ip=ip, version=cseq, direction=direction)
            answer = caller.renegotiate(dialog, method, cseq, offer)
            assert _sdp_rtp_endpoint(answer) == leg_a
            assert f"a={direction}\r\n" in answer

        bye_cseq = 2
        if scenario == "source-validation":
            wrong_port = bind_rtp()
            foreign = bind_rtp("127.0.0.2", wrong_port.getsockname()[1])
            reject("foreign IP before latch", foreign, leg_a)
        exchange("initial", caller_rtp, caller_rtp)

        if scenario == "source-validation":
            reject("wrong source port after latch", wrong_port, leg_a)
            exchange("after wrong port", caller_rtp, caller_rtp)
        elif scenario == "inactive-resume":
            renegotiate("INVITE", 2, direction="inactive")
            probe(caller_rtp, leg_a)
            probe(callee_rtp, leg_b)
            assert_no_relay("inactive media")
            renegotiate("INVITE", 3)
            resumed = bind_rtp()
            exchange("resumed", resumed, caller_rtp)
            reject("old caller port after resume", caller_rtp, leg_a)
            exchange("resumed again", resumed, caller_rtp)
            bye_cseq = 4
        elif scenario.endswith("-codec"):
            new_source = bind_rtp()
            reject("new source port before codec change", new_source, leg_a)

            method = "INVITE" if scenario == "reinvite-codec" else "UPDATE"
            offer = _raw_sdp(caller_port, ip=ports.local_ip, version=2).replace(
                "RTP/AVP 0\r\na=rtpmap:0 PCMU/8000", "RTP/AVP 9\r\na=rtpmap:9 G722/8000"
            )
            answer = caller.renegotiate(dialog, method, 2, offer)
            assert _sdp_rtp_endpoint(answer) == leg_a
            assert "a=sendrecv\r\n" in answer
            assert re.search(r"^m=audio \d+ RTP/AVP 9\r?$", answer, re.MULTILINE), answer

            def assert_transcoded_relay(label):
                probe(new_source, leg_a, payload_type=9)
                readable, _, _ = select.select([callee_rtp], [], [], 2)
                assert readable, f"new source port did not relay {label}\n{sbc_engine.log_tail()}"
                packet, source = callee_rtp.recvfrom(2048)
                assert source == leg_b
                assert len(packet) > 12 and packet[0] >> 6 == 2 and (packet[1] & 0x7F) == 0

            assert_transcoded_relay("after codec change")
            reject("old source port after codec change", caller_rtp, leg_a, payload_type=9)
            assert_transcoded_relay("after old source port was rejected")
            bye_cseq = 3
        else:
            new_sink = bind_rtp("127.0.0.2", caller_port)
            old_ip_source = bind_rtp()
            new_source = bind_rtp("127.0.0.2", old_ip_source.getsockname()[1])
            renegotiate("INVITE" if scenario == "reinvite-ip" else "UPDATE", 2, ip="127.0.0.2")
            exchange("new media IP", new_source, new_sink)
            reject("old media IP", old_ip_source, leg_a)
            exchange("after old IP", new_source, new_sink)
            bye_cseq = 3

        caller.bye(dialog, bye_cseq)
        caller.response("BYE", dialog.call_id, 200)
        output, _ = sipp.communicate(timeout=5)
        assert sipp.returncode == 0, output


def _reject_at_call_cap(
    caller: _RawSipPeer, *, retransmit: bool = False, destination: str = "service"
) -> _InboundDialog:
    rejected = caller.invite(destination=destination)
    rejected.final = caller.response("INVITE", rejected.call_id, 503).text
    if retransmit:
        caller.send(rejected.invite)
        assert caller.response("INVITE", rejected.call_id, 503).text == rejected.final
    caller.ack(rejected)
    return rejected


def _assert_call_cap_history(stub, call_id: str) -> None:
    terminated = stub.wait_for_call_terminated(call_id)
    assert terminated["status"] == "Failed", terminated
    assert terminated["failure_reason"] == "call-cap-exceeded", terminated
    assert terminated.get("duration_seconds") is None, terminated
    events = [
        event["type"]
        for event in stub.events_since(0)
        if event.get(event["type"], {}).get("sip_call_id") == call_id
    ]
    assert events == ["call_started", "call_terminated"], events


def _answer_pending_call(caller: _RawSipPeer, callee: _RawSipPeer, call: _B2buaCall) -> None:
    callee.reply(
        call.outgoing_invite, 200, to_tag=_sip_tag(call.outgoing_progress, "To"), body=_raw_sdp(42000)
    )
    callee.request("ACK", call.outgoing_call_id)
    _confirm_ingress_call(caller, call.incoming)


def _assert_call_cap_recovery(caller: _RawSipPeer, callee: _RawSipPeer, *, destination: str = "service") -> None:
    recovered = _start_raw_call(caller, callee, confirm=True, destination=destination)
    _end_call_from_caller(caller, callee, recovered.incoming, recovered.outgoing_call_id)


def _assert_failed_call_not_answered(stub, call_id: str) -> None:
    terminated = stub.wait_for_call_terminated(call_id)
    assert terminated.get("duration_seconds") is None, terminated


@pytest.fixture
def call_cap_peers(ports):
    with (
        closing(_RawSipPeer(ports.sbc_port)) as caller,
        closing(_RawSipPeer(ports.sbc_port, ports.callee_port)) as callee,
    ):
        yield caller, callee


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 2}}], indirect=True, scope="function")
def test_b2bua_call_cap_rejects_excess_calls(sbc_engine, call_cap_peers, routes_stub_server):
    caller, callee = call_cap_peers
    calls = [_start_raw_call(caller, callee, confirm=True) for _ in range(2)]
    rejected = _reject_at_call_cap(caller)
    callee.assert_no_request("INVITE")
    _assert_call_cap_history(routes_stub_server, rejected.call_id)
    for call in calls:
        caller.assert_no_request("BYE", call.incoming.call_id)
        callee.assert_no_request("BYE", call.outgoing_call_id)
        _end_call_from_caller(caller, callee, call.incoming, call.outgoing_call_id)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
@pytest.mark.parametrize("progress", [180, 183], ids=["ringing", "early-media"])
def test_b2bua_call_cap_counts_pending_calls(sbc_engine, ports, call_cap_peers, progress):
    caller, callee = call_cap_peers
    with (
        socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as caller_rtp,
        socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as callee_rtp,
    ):
        caller_rtp.bind((ports.local_ip, 0))
        callee_rtp.bind((ports.local_ip, 0))
        caller_rtp.settimeout(2)
        incoming = caller.invite(body=_raw_sdp(caller_rtp.getsockname()[1]))
        outbound = callee.request("INVITE")
        answer = _raw_sdp(callee_rtp.getsockname()[1])
        callee.reply(outbound, progress, to_tag="pending", body=answer if progress == 183 else "")
        incoming.provisional = caller.response("INVITE", incoming.call_id, progress).text
        _reject_at_call_cap(caller)
        callee.assert_no_request("INVITE")
        if progress == 183:
            _sdp_rtp_endpoint(incoming.provisional)
            packet = struct.pack("!BBHII", 0x80, 0, 1, 160, 12345) + bytes(160)
            callee_rtp.sendto(packet, _sdp_rtp_endpoint(outbound.text))
            assert caller_rtp.recvfrom(2048)[0] == packet
        callee.reply(outbound, 200, to_tag="pending", body=answer if progress == 180 else "")
        outbound_id = _header_value(outbound.text, "Call-ID")
        callee.request("ACK", outbound_id)
        _confirm_ingress_call(caller, incoming)
        _end_call_from_caller(caller, callee, incoming, outbound_id)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
@pytest.mark.parametrize("initiator", ["caller", "callee"])
def test_b2bua_call_cap_releases_slot_on_bye(sbc_engine, call_cap_peers, initiator):
    caller, callee = call_cap_peers
    call = _start_raw_call(caller, callee, confirm=True)
    _reject_at_call_cap(caller)
    callee.assert_no_request("INVITE")
    if initiator == "caller":
        _end_call_from_caller(caller, callee, call.incoming, call.outgoing_call_id)
    else:
        callee.bye_from_callee(call.outgoing_invite, call.outgoing_progress)
        caller.reply(caller.request("BYE", call.incoming.call_id), 200)
        callee.response("BYE", call.outgoing_call_id, 200)
    _assert_call_cap_recovery(caller, callee)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
def test_b2bua_call_cap_releases_slot_on_cancel(sbc_engine, call_cap_peers):
    caller, callee = call_cap_peers
    call = _start_raw_call(caller, callee, confirm=False)
    _reject_at_call_cap(caller)
    callee.assert_no_request("INVITE")
    caller.cancel(call.incoming)
    caller.response("CANCEL", call.incoming.call_id, 200)
    cancel = callee.request("CANCEL", call.outgoing_call_id)
    callee.reply(cancel, 200)
    callee.reply(call.outgoing_invite, 487, to_tag=_sip_tag(call.outgoing_progress, "To"))
    callee.request("ACK", call.outgoing_call_id)
    call.incoming.final = caller.response("INVITE", call.incoming.call_id, 487).text
    caller.ack(call.incoming)
    _assert_call_cap_recovery(caller, callee)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
@pytest.mark.parametrize("status", [404, 486])
def test_b2bua_call_cap_releases_slot_on_failure(sbc_engine, call_cap_peers, routes_stub_server, status):
    caller, callee = call_cap_peers
    failed = caller.invite()
    outbound = callee.request("INVITE")
    callee.reply(outbound, status, to_tag="failed")
    callee.request("ACK", _header_value(outbound.text, "Call-ID"))
    failed.final = caller.final_response("INVITE", failed.call_id, timeout_s=6).text
    assert _sip_status(failed.final) == status, failed.final
    caller.ack(failed)
    _assert_failed_call_not_answered(routes_stub_server, failed.call_id)
    _assert_call_cap_recovery(caller, callee)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
def test_b2bua_call_cap_releases_slot_on_timeout(sbc_engine, call_cap_peers, routes_stub_server):
    caller, callee = call_cap_peers
    failed = caller.invite()
    outbound = callee.request("INVITE")
    outbound_id = _header_value(outbound.text, "Call-ID")
    callee.reply(outbound, 100)
    failed.final = caller.final_response("INVITE", failed.call_id, timeout_s=6).text
    assert _sip_status(failed.final) == 408, failed.final
    caller.ack(failed)
    callee.reply(callee.request("CANCEL", outbound_id), 200)
    callee.reply(outbound, 487, to_tag="timed-out")
    callee.request("ACK", outbound_id)
    _assert_failed_call_not_answered(routes_stub_server, failed.call_id)
    _assert_call_cap_recovery(caller, callee)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
def test_b2bua_call_cap_releases_slot_on_media_failure(sbc_engine, call_cap_peers, routes_stub_server):
    caller, callee = call_cap_peers
    offer = _raw_sdp(41000).replace("RTP/AVP 0", "RTP/AVP 18").replace("rtpmap:0 PCMU/8000", "rtpmap:18 G729/8000")
    failed = caller.invite(body=offer)
    outbound = callee.request("INVITE")
    outbound_id = _header_value(outbound.text, "Call-ID")
    callee.reply(outbound, 200, to_tag="failed", body=_raw_sdp(42000))
    callee.request("ACK", outbound_id)
    callee.reply(callee.request("BYE", outbound_id), 200)
    failed.final = caller.final_response("INVITE", failed.call_id, timeout_s=6).text
    assert _sip_status(failed.final) == 500, failed.final
    caller.ack(failed)
    _assert_failed_call_not_answered(routes_stub_server, failed.call_id)
    _assert_call_cap_recovery(caller, callee)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
def test_b2bua_call_cap_releases_slot_on_missing_route(sbc_engine, call_cap_peers, routes_stub_server):
    caller, callee = call_cap_peers
    failed = caller.invite(destination="unmatched-call-cap")
    failed.final = caller.final_response("INVITE", failed.call_id, timeout_s=6).text
    assert _sip_status(failed.final) == 403, failed.final
    caller.ack(failed)
    _assert_failed_call_not_answered(routes_stub_server, failed.call_id)
    callee.assert_no_request("INVITE")
    _assert_call_cap_recovery(caller, callee)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
def test_b2bua_call_cap_releases_slot_on_failover_exhaustion(sbc_engine, ports, call_cap_peers, routes_stub_server):
    caller, callee = call_cap_peers
    with closing(_RawSipPeer(ports.sbc_port, ports.first_target_port)) as first_target:
        failed = caller.invite(destination="failover-503")
        first_outbound = first_target.request("INVITE")
        first_target.reply(first_outbound, 503, to_tag="first-failed")
        first_target.request("ACK", _header_value(first_outbound.text, "Call-ID"))
        outbound = callee.request("INVITE")
        callee.reply(outbound, 503, to_tag="failed")
        callee.request("ACK", _header_value(outbound.text, "Call-ID"))
        failed.final = caller.final_response("INVITE", failed.call_id, timeout_s=6).text
        assert _sip_status(failed.final) == 503, failed.final
        caller.ack(failed)
        _assert_failed_call_not_answered(routes_stub_server, failed.call_id)
        _assert_call_cap_recovery(caller, callee)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
def test_b2bua_call_cap_retains_slot_during_failover(sbc_engine, ports, call_cap_peers):
    caller, callee = call_cap_peers
    with closing(_RawSipPeer(ports.sbc_port, ports.raw_silent_target_port)) as first_target:
        incoming = caller.invite(destination="failover-raw-timeout")
        first = first_target.request("INVITE")
        outgoing = callee.request("INVITE")
        assert _header_value(first.text, "Call-ID") != _header_value(outgoing.text, "Call-ID")
        provisional = callee.reply(outgoing, 180, to_tag="successor")
        incoming.provisional = caller.response("INVITE", incoming.call_id, 180).text
        _reject_at_call_cap(caller)
        callee.assert_no_request("INVITE")
        call = _B2buaCall(incoming, outgoing, provisional)
        _answer_pending_call(caller, callee, call)
        _end_call_from_caller(caller, callee, incoming, call.outgoing_call_id)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 2}}], indirect=True, scope="function")
def test_b2bua_call_cap_handles_invite_retransmissions(sbc_engine, call_cap_peers, routes_stub_server):
    caller, callee = call_cap_peers
    first = _start_raw_call(caller, callee, confirm=False)
    caller.send(first.incoming.invite)
    assert caller.response("INVITE", first.incoming.call_id, 180).text == first.incoming.provisional
    callee.assert_no_request("INVITE")
    _answer_pending_call(caller, callee, first)
    second = _start_raw_call(caller, callee, confirm=True)
    rejected = _reject_at_call_cap(caller, retransmit=True)
    callee.assert_no_request("INVITE")
    _end_call_from_caller(caller, callee, first.incoming, first.outgoing_call_id)
    _end_call_from_caller(caller, callee, second.incoming, second.outgoing_call_id)
    routes_stub_server.wait_for_call_terminated(second.incoming.call_id)
    _assert_call_cap_history(routes_stub_server, rejected.call_id)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 0}}], indirect=True, scope="function")
def test_b2bua_call_cap_disabled(sbc_engine, ports, render_scenario, run_sipp_callee):
    callee = render_scenario("callee.xml.j2", scenario_name="unlimited_calls", timed_probes=[])
    with closing(_RawSipPeer(ports.sbc_port)) as caller, run_sipp_callee(callee, calls=5):
        calls = []
        for _ in range(5):
            dialog = caller.invite()
            _confirm_ingress_call(caller, dialog)
            calls.append(dialog)
        for dialog in calls:
            _finish_ingress_call(caller, dialog)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 2}}], indirect=True, scope="function")
def test_b2bua_call_cap_is_global(sbc_engine, ports):
    with (
        closing(_RawSipPeer(ports.sbc_port, local_ip="127.0.0.2")) as first,
        closing(_RawSipPeer(ports.sbc_port, local_ip="127.0.0.3")) as second,
        closing(_RawSipPeer(ports.sbc_port, local_ip="127.0.0.4")) as third,
        closing(_RawSipPeer(ports.sbc_port, ports.callee_port)) as callee,
    ):
        established = []
        for caller, destination in [(first, "service"), (second, "123")]:
            incoming = caller.invite(destination=destination)
            outgoing = _answer_failover_attempt(caller, callee, incoming)
            assert outgoing.text.startswith(f"INVITE sip:{destination}@"), outgoing.text
            established.append((caller, incoming, _header_value(outgoing.text, "Call-ID")))
        _reject_at_call_cap(third, destination="rewrite-123")
        callee.assert_no_request("INVITE")
        for caller, incoming, outgoing_id in established:
            _end_call_from_caller(caller, callee, incoming, outgoing_id)


@pytest.fixture
def reject_scoped_call(render_scenario, run_sipp_client):
    def reject(destination: str) -> str:
        scenario = render_scenario(
            "caller.xml.j2", scenario_name="scoped_call_cap", destination=destination, expected_status=503
        )
        trace = run_sipp_client(scenario, trace=True)
        return _header_value(trace, "Call-ID")

    return reject


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 10}}], indirect=True, scope="function")
@pytest.mark.parametrize("initial_routes", [1], indirect=True, ids=["one-call-per-rule"])
def test_b2bua_rule_call_cap(sbc_engine, ports, call_cap_peers, reject_scoped_call, routes_stub_server):
    caller, successor = call_cap_peers
    with closing(_RawSipPeer(ports.sbc_port, ports.first_target_port)) as first:
        pending = _start_raw_call(caller, first, confirm=False, destination="limited")
        rejected_id = reject_scoped_call("limited")
        first.assert_no_request("INVITE")
        successor.assert_no_request("INVITE")

        _assert_call_cap_recovery(caller, successor, destination="service")
        _answer_pending_call(caller, first, pending)
        _end_call_from_caller(caller, first, pending.incoming, pending.outgoing_call_id)
        _assert_call_cap_recovery(caller, first, destination="limited")
        _assert_call_cap_history(routes_stub_server, rejected_id)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 10}}], indirect=True, scope="function")
@pytest.mark.parametrize("sip_users", [{"alice": 1}], indirect=True, ids=["one-call-for-alice"])
def test_b2bua_user_call_cap(
    sbc_engine, ports, call_cap_peers, render_register, run_sipp_register, other_registered_user,
    reject_scoped_call, routes_stub_server,
):
    alice, callee = call_cap_peers
    bob_ip = "127.0.0.2"
    run_sipp_register(render_register("alice"), source_ip=ports.local_ip)
    run_sipp_register(render_register("bob", user=other_registered_user), source_ip=bob_ip)
    with closing(_RawSipPeer(ports.sbc_port, local_ip=bob_ip)) as bob:
        active = _start_raw_call(alice, callee, confirm=True)
        rejected_id = reject_scoped_call("123")
        for destination in ("blocked", "unmatched-call-cap"):
            denied = alice.invite(destination=destination)
            denied.final = alice.final_response("INVITE", denied.call_id).text
            assert _sip_status(denied.final) == 403, denied.final
            alice.ack(denied)
            terminated = routes_stub_server.wait_for_call_terminated(denied.call_id)
            assert terminated["status"] == "Failed", terminated
            request_uri = denied.invite.split()[1]
            assert terminated["failure_reason"] == f"route policy rejected {request_uri}", terminated

        callee.assert_no_request("INVITE")
        _assert_call_cap_recovery(bob, callee, destination="123")
        _end_call_from_caller(alice, callee, active.incoming, active.outgoing_call_id)
        _assert_call_cap_recovery(alice, callee, destination="123")
        _assert_call_cap_history(routes_stub_server, rejected_id)


@pytest.mark.requires_stub
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 10}}], indirect=True, scope="function")
@pytest.mark.parametrize(
    "sip_users", [[SipUserFixture("alice@sales", "example.com", "secret123", max_calls=1)]], scope="session"
)
def test_b2bua_user_call_cap_with_at_in_username(
    sbc_engine, sip_users, call_cap_peers, render_register, run_sipp_register, routes_stub_server,
):
    caller, callee = call_cap_peers
    user = sip_users[0]
    registration = render_register(
        "alice_sales", user=user, username=urllib.parse.quote(user.username), digest_username=user.username
    )
    run_sipp_register(registration)
    active = _start_raw_call(caller, callee, confirm=True)
    rejected = _reject_at_call_cap(caller)
    callee.assert_no_request("INVITE")
    _assert_call_cap_history(routes_stub_server, rejected.call_id)
    _end_call_from_caller(caller, callee, active.incoming, active.outgoing_call_id)


@pytest.fixture
def call_cap_backend_route(request, ports, sbc_engine):
    base_url = request.config.getoption("--live-backend-url")
    destination = f"call-cap-{uuid.uuid4().hex}"
    status, raw = _backend_call(
        base_url,
        "POST",
        "/api/b2bua/routes",
        {
            "id": destination,
            "priority": 1,
            "match": {"dest_pattern": destination, "source_cidr": []},
            "action": "route",
            "targets": [{"kind": "sip", "address": ports.local_ip, "port": ports.callee_port}],
            "rewrite": {},
        },
    )
    assert status == 201, raw
    try:
        status, raw = _backend_call(base_url, "GET", "/api/b2bua/routes")
        assert status == 200, raw
        snapshot = json.loads(raw)["data"]
        marker = f"applied routing table '{snapshot['table_id']}' version {snapshot['version']} with"
        assert _wait_for_log(sbc_engine, marker, 0), sbc_engine.log_tail()
        yield destination
    finally:
        status, raw = _backend_call(base_url, "DELETE", f"/api/b2bua/routes/{destination}")
        assert status == 200, raw


@pytest.mark.requires_backend
@pytest.mark.parametrize("sbc_engine", [{"sip": {"max_concurrent_calls": 1}}], indirect=True, scope="function")
def test_b2bua_call_cap_rejection_persisted_by_backend(
    call_cap_backend_route, sbc_engine, call_cap_peers, request
):
    caller, callee = call_cap_peers
    base_url = request.config.getoption("--live-backend-url")
    admitted = _start_raw_call(caller, callee, confirm=True, destination=call_cap_backend_route)
    rejected = _reject_at_call_cap(caller, retransmit=True, destination=call_cap_backend_route)
    callee.assert_no_request("INVITE")
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        status, raw = fetch_control_plane_calls(base_url)
        assert status == 200, raw
        rows = [row for row in json.loads(raw)["data"]["rows"] if row["sipCallId"] == rejected.call_id]
        if rows:
            break
        time.sleep(0.05)
    else:
        pytest.fail(f"backend did not persist rejected call {rejected.call_id}")
    assert len(rows) == 1, rows
    assert rows[0]["status"] == "Failed", rows
    assert rows[0]["failureReason"] == "call-cap-exceeded", rows
    assert rows[0].get("durationSeconds") is None, rows
    status, raw = _backend_call(base_url, "GET", "/api/calls/active")
    assert status == 200, raw
    active_ids = {row["sipCallId"] for row in json.loads(raw)["data"]}
    assert admitted.incoming.call_id in active_ids
    assert rejected.call_id not in active_ids
    _end_call_from_caller(caller, callee, admitted.incoming, admitted.outgoing_call_id)


@pytest.mark.requires_stub
@pytest.mark.parametrize(
    "sbc_engine",
    [{"logging": {"level": "debug"}, "sip.health_probe": {"interval_s": 3, "timeout_ms": 2000}}],
    indirect=True,
)
def test_route_target_health_monitor(sbc_engine, ports, routes_stub_server, initial_routes, registered_user):
    interval = 3.0
    peer = _RawSipPeer(ports.sbc_port)
    registered = _RawSipPeer(ports.sbc_port)
    replacement = _RawSipPeer(ports.sbc_port)
    caller = _RawSipPeer(ports.sbc_port)
    target = RouteTarget("sip", "127.0.0.1", peer._port)
    registered_target = RouteTarget("registered", f"{registered_user.username}@{registered_user.realm}")
    rules = [
        RouteRule("probe-service", "service", 20, (target,)),
        RouteRule("duplicate", "other", 20, (target,)),
        RouteRule("registered", "registered", 20, (registered_target,)),
    ]
    seen = set()

    def next_probe(endpoint=peer):
        probe = endpoint._receive(
            lambda message: _sip_method(message) == "OPTIONS" and _header_value(message, "Call-ID") not in seen,
            timeout_s=interval + 8,
        )
        seen.add(_header_value(probe.text, "Call-ID"))
        return probe

    def assert_health(transition, start):
        assert _wait_for_log(
            sbc_engine, f"SIP target 127.0.0.1:{peer._port} health {transition}", start, timeout_s=8
        ), sbc_engine.log_tail()

    try:
        registered.register(registered_user)
        start = len(sbc_engine.log_lines)
        routes_stub_server.push_routes(rules)
        assert _wait_for_log(sbc_engine, "applied routing table", start)
        first = next_probe()
        first_time = time.monotonic()
        peer.reply(first, 200, to_tag="probe")
        second = next_probe()
        assert interval - 1 <= time.monotonic() - first_time <= interval + 3
        peer.reply(second, 200, to_tag="probe")
        assert_health("unknown -> up", start)
        registered.assert_no_request("OPTIONS")

        # An invalid replacement must keep the current monitoring and routing.
        start = len(sbc_engine.log_lines)
        routes_stub_server.push_routes([RouteRule("invalid", "_[]", 20, (target,))])
        assert _wait_for_log(sbc_engine, "rejected route snapshot", start)

        # Leave three distinct transactions unanswered, including retransmissions.
        for _ in range(3):
            next_probe()
        assert_health("up -> down", start)

        start = len(sbc_engine.log_lines)
        first_recovery = next_probe()
        # Establish a normal call while the probe is outstanding.
        call = _start_raw_call(caller, peer, confirm=True)
        _end_call_from_caller(caller, peer, call.incoming, call.outgoing_call_id)
        peer.reply(first_recovery, 200, to_tag="probe")
        peer.reply(next_probe(), 503, to_tag="probe")
        assert_health("down -> up", start)

        start = len(sbc_engine.log_lines)
        replacement_target = RouteTarget("sip", "127.0.0.1", replacement._port)
        routes_stub_server.push_routes([RouteRule("replacement", "service", 20, (replacement_target,))])
        assert _wait_for_log(sbc_engine, "applied routing table", start)
        next_probe(replacement)
        # The former target and the registered target have received no new probes.
        peer._assert_no_message(
            lambda message: _sip_method(message) == "OPTIONS" and _header_value(message, "Call-ID") not in seen,
            timeout_s=0.2,
        )
        registered.assert_no_request("OPTIONS")

        assert sbc_engine.process is not None
        sbc_engine.process.terminate()
        assert sbc_engine.process.wait(timeout=5) == 0, sbc_engine.log_tail()
        assert _wait_for_log(sbc_engine, "SBC stopped", start)
    finally:
        routes_stub_server.set_routes(initial_routes)
        for endpoint in (peer, registered, replacement, caller):
            endpoint.close()

@pytest.mark.requires_stub
@pytest.mark.parametrize(
    "sbc_engine",
    [{"sip.health_probe": {"interval_s": 2, "timeout_ms": 750, "failure_threshold": 1, "success_threshold": 3}}],
    indirect=True, scope="function",
)
def test_health_probe_custom_settings(sbc_engine, ports, routes_stub_server, initial_routes):
    peer = _RawSipPeer(ports.sbc_port)
    target = RouteTarget("sip", "127.0.0.1", peer._port)
    seen = set()
    health = f"SIP target 127.0.0.1:{peer._port} health "

    def next_probe():
        probe = peer._receive(
            lambda message: _sip_method(message) == "OPTIONS" and _header_value(message, "Call-ID") not in seen,
            timeout_s=4,
        )
        seen.add(_header_value(probe.text, "Call-ID"))
        return probe

    try:
        start = len(sbc_engine.log_lines)
        routes_stub_server.push_routes([RouteRule("probe", "service", 20, (target,))])
        assert _wait_for_log(sbc_engine, "applied routing table", start)
        next_probe()
        first_time = time.monotonic()
        assert _wait_for_log(sbc_engine, health + "unknown -> down", start, timeout_s=1.5)
        assert 0.5 <= time.monotonic() - first_time <= 1.5

        second = next_probe()
        assert 1.7 <= time.monotonic() - first_time <= 2.7
        peer.reply(second, 200, to_tag="probe")
        peer.reply(next_probe(), 503, to_tag="probe")
        third_success = next_probe()
        assert not any(health + "down -> up" in line for line in sbc_engine.log_lines[start:])
        peer.reply(third_success, 200, to_tag="probe")
        assert _wait_for_log(sbc_engine, health + "down -> up", start)
    finally:
        routes_stub_server.set_routes(initial_routes)
        peer.close()


@pytest.mark.requires_stub
@pytest.mark.parametrize(
    "sbc_engine",
    [{"sip.health_probe": {"interval_s": 2, "timeout_ms": 3000, "failure_threshold": 1, "success_threshold": 1}}],
    indirect=True, scope="function",
)
def test_health_probe_independent_targets(sbc_engine, ports, routes_stub_server, initial_routes):
    with closing(_RawSipPeer(ports.sbc_port)) as peer_a, closing(_RawSipPeer(ports.sbc_port)) as peer_b:
        targets = tuple(RouteTarget("sip", "127.0.0.1", peer._port) for peer in (peer_a, peer_b))
        health_a = f"SIP target 127.0.0.1:{peer_a._port} health "
        health_b = f"SIP target 127.0.0.1:{peer_b._port} health "
        seen = set()

        def next_probe(peer):
            probe = peer._receive(
                lambda message: _sip_method(message) == "OPTIONS" and _header_value(message, "Call-ID") not in seen,
                timeout_s=5,
            )
            seen.add(_header_value(probe.text, "Call-ID"))
            return probe

        try:
            start = len(sbc_engine.log_lines)
            routes_stub_server.push_routes([RouteRule("probe", "service", 20, targets)])
            assert _wait_for_log(sbc_engine, "applied routing table", start)

            # Both transactions are outstanding before A replies and B is left to time out.
            first_a = next_probe(peer_a)
            next_probe(peer_b)
            peer_a.reply(first_a, 200, to_tag="probe-a")
            assert _wait_for_log(sbc_engine, health_a + "unknown -> up", start), sbc_engine.log_tail()
            peer_a.reply(next_probe(peer_a), 200, to_tag="probe-a")
            assert _wait_for_log(sbc_engine, health_b + "unknown -> down", start), sbc_engine.log_tail()

            recovery_start = len(sbc_engine.log_lines)
            peer_b.reply(next_probe(peer_b), 200, to_tag="probe-b")
            assert _wait_for_log(sbc_engine, health_b + "down -> up", recovery_start), sbc_engine.log_tail()
            peer_a.reply(next_probe(peer_a), 200, to_tag="probe-a")

            lines = sbc_engine.log_lines[start:]
            assert [line.split(health_a, 1)[1] for line in lines if health_a in line] == ["unknown -> up"]
            assert [line.split(health_b, 1)[1] for line in lines if health_b in line] == [
                "unknown -> down", "down -> up",
            ]
            assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()
        finally:
            routes_stub_server.set_routes(initial_routes)


@pytest.mark.requires_stub
@pytest.mark.parametrize(
    "sbc_engine", [{"sip.health_probe": {"interval_s": 1, "timeout_ms": 0, "failure_threshold": 1}}],
    indirect=True, scope="function",
)
def test_health_probe_default_timeout(sbc_engine, ports, routes_stub_server, initial_routes):
    peer = _RawSipPeer(ports.sbc_port)
    try:
        start = len(sbc_engine.log_lines)
        target = RouteTarget("sip", "127.0.0.1", peer._port)
        routes_stub_server.push_routes([RouteRule("probe", "service", 20, (target,))])
        assert _wait_for_log(sbc_engine, "applied routing table", start)
        peer.request("OPTIONS")
        first_time = time.monotonic()
        health = f"SIP target 127.0.0.1:{peer._port} health unknown -> down"
        assert _wait_for_log(sbc_engine, health, start, timeout_s=7)
        assert 4.5 <= time.monotonic() - first_time <= 7
    finally:
        routes_stub_server.set_routes(initial_routes)
        peer.close()


def _wait_for_endpoint_health(sbc_engine, responses, expected, start, timeout_s=10):
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if all(
            any(f"SIP target 127.0.0.1:{peer._port} health {transition}" in line
                for line in sbc_engine.log_lines[start:])
            for peer, transition in expected.items()
        ):
            return
        readable, _, _ = select.select([peer._sock for peer in responses], [], [], 0.05)
        for peer, status in responses.items():
            queued = [message for message in peer._pending if _sip_method(message.text) == "OPTIONS"]
            peer._pending = [message for message in peer._pending if _sip_method(message.text) != "OPTIONS"]
            if peer._sock in readable:
                data, source = peer._sock.recvfrom(65535)
                message = _SipDatagram(data.decode(errors="replace"), source)
                if _sip_method(message.text) == "OPTIONS":
                    queued.append(message)
                else:
                    peer._pending.append(message)
            for message in queued:
                if status is not None:
                    peer.reply(message, status, to_tag="probe")
    pytest.fail(f"health transitions did not complete: {sbc_engine.log_tail()}")


@pytest.mark.requires_stub
@pytest.mark.parametrize(
    "sbc_engine",
    [{"sip.health_probe": {"interval_s": 2, "timeout_ms": 500, "failure_threshold": 1, "success_threshold": 1}}],
    indirect=True, scope="function",
)
@pytest.mark.parametrize(
    "down_index,recover,registered,replace_snapshot",
    [(0, False, False, False), (1, False, False, False), (1, True, False, False),
     (0, False, True, False), (1, False, False, True)]
)
def test_b2bua_health_rechecked_on_captured_route(
    sbc_engine, ports, routes_stub_server, initial_routes, registered_user, down_index, recover, registered, replace_snapshot
):
    with (
        closing(_RawSipPeer(ports.sbc_port)) as caller,
        closing(_RawSipPeer(ports.sbc_port)) as first,
        closing(_RawSipPeer(ports.sbc_port)) as second,
    ):
        peers = (first, second)
        down = peers[down_index]
        up = peers[1 - down_index]
        targets = tuple(RouteTarget("sip", "127.0.0.1", peer._port, timeout_ms=10000) for peer in peers)
        if registered:
            up.register(registered_user)
            targets = (
                targets[0],
                RouteTarget("registered", f"{registered_user.username}@{registered_user.realm}"),
                targets[1],
            )
        seen = set()

        def next_probe(peer):
            probe = peer._receive(
                lambda message: _sip_method(message) == "OPTIONS" and _header_value(message, "Call-ID") not in seen,
                timeout_s=5,
            )
            seen.add(_header_value(probe.text, "Call-ID"))
            return probe

        try:
            start = len(sbc_engine.log_lines)
            routes_stub_server.push_routes([RouteRule("health-call", "service", 20, targets)])
            assert _wait_for_log(sbc_engine, "applied routing table", start)
            up.reply(next_probe(up), 200, to_tag="probe-up")
            next_probe(down)
            for peer, transition in ((up, "unknown -> up"), (down, "unknown -> down")):
                assert _wait_for_log(
                    sbc_engine, f"SIP target 127.0.0.1:{peer._port} health {transition}", start,
                ), sbc_engine.log_tail()

            incoming = caller.invite()
            outbound = up.request("INVITE")
            assert outbound.text.startswith(f"INVITE sip:service@127.0.0.1:{up._port} "), outbound.text
            if recover:
                start = len(sbc_engine.log_lines)
                down.reply(next_probe(down), 200, to_tag="probe-recovered")
                assert _wait_for_log(
                    sbc_engine, f"SIP target 127.0.0.1:{down._port} health down -> up", start,
                ), sbc_engine.log_tail()

            if replace_snapshot:
                start = len(sbc_engine.log_lines)
                routes_stub_server.push_routes([RouteRule("replacement", "service", 20, (targets[down_index],))])
                assert _wait_for_log(sbc_engine, "applied routing table", start)

            up.reply(outbound, 503, to_tag="actual-attempt")
            up.request("ACK", _header_value(outbound.text, "Call-ID"))
            if registered:
                incoming.final = caller.response("INVITE", incoming.call_id, 503).text
                caller.ack(incoming)
                terminated = routes_stub_server.wait_for_call_terminated(incoming.call_id)
                assert terminated["status"] == "Failed", terminated
                assert terminated["failure_reason"] == "callee rejected the call with 503", terminated
                down.assert_no_request("INVITE", timeout_s=0.5)
            else:
                successor = _answer_failover_attempt(caller, down, incoming)
                _end_call_from_caller(caller, down, incoming, _header_value(successor.text, "Call-ID"))
                assert routes_stub_server.wait_for_call_terminated(incoming.call_id)["status"] == "Success"
            up._assert_no_message(
                lambda message: _sip_method(message) == "INVITE"
                and _header_value(message, "Call-ID") != _header_value(outbound.text, "Call-ID"),
                timeout_s=0.25,
            )
            if replace_snapshot:
                incoming = caller.invite()
                outbound = _answer_failover_attempt(caller, down, incoming)
                up.assert_no_request("INVITE")
                _end_call_from_caller(caller, down, incoming, _header_value(outbound.text, "Call-ID"))
                assert routes_stub_server.wait_for_call_terminated(incoming.call_id)["status"] == "Success"
            assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()
        finally:
            routes_stub_server.set_routes(initial_routes)


@pytest.mark.requires_stub
@pytest.mark.parametrize(
    "sbc_engine",
    [{"sip.health_probe": {"interval_s": 2, "timeout_ms": 500, "failure_threshold": 1, "success_threshold": 1}}],
    indirect=True, scope="function",
)
@pytest.mark.parametrize(
    "target_count,statuses,send_progress,mixed_health",
    [
        pytest.param(3, (503, 502, 200), False, False, id="ordered-success"),
        pytest.param(1, (200,), False, False, id="single-down-success"),
        pytest.param(3, (503, 502, 504), False, False, id="exhausted-last-status"),
        pytest.param(3, (503,), True, False, id="progress-stops-retry"),
        pytest.param(3, (200,), False, True, id="mixed-success"),
        pytest.param(3, (503,), True, True, id="mixed-progress"),
        pytest.param(3, (486,), False, True, id="mixed-terminal"),
        pytest.param(3, (503, 504), False, True, id="mixed-final-failure"),
    ],
)
def test_b2bua_health_all_down_fail_open(
    sbc_engine, ports, routes_stub_server, initial_routes, target_count, statuses, send_progress, mixed_health
):
    with ExitStack() as stack:
        caller = stack.enter_context(closing(_RawSipPeer(ports.sbc_port)))
        peers = [stack.enter_context(closing(_RawSipPeer(ports.sbc_port))) for _ in range(target_count)]
        targets = tuple(RouteTarget("sip", "127.0.0.1", peer._port, timeout_ms=10000) for peer in peers)
        try:
            start = len(sbc_engine.log_lines)
            routes_stub_server.push_routes([RouteRule("all-down", "service", 20, targets)])
            assert _wait_for_log(sbc_engine, "applied routing table", start), sbc_engine.log_tail()
            eligible = peers[1:] if mixed_health else peers
            _wait_for_endpoint_health(
                sbc_engine,
                {peer: 200 if mixed_health and peer in eligible else None for peer in peers},
                {peer: "unknown -> up" if mixed_health and peer in eligible else "unknown -> down" for peer in peers},
                start,
            )

            if mixed_health and statuses == (503, 504):
                eligible = peers[1:] + peers[:1]
                statuses = (*statuses, 504)
            incoming = caller.invite()
            attempt_uris = []
            for index, status in enumerate(statuses):
                peer = eligible[index]
                outbound = peer.request("INVITE")
                attempt_uris.append(outbound.text.split(" ", 2)[1])
                outbound_id = _header_value(outbound.text, "Call-ID")
                peer.reply(outbound, 100)
                # Check all other sockets before releasing the active attempt.
                for other in peers:
                    if other is not peer:
                        other.assert_no_request("INVITE", timeout_s=0.1)
                if send_progress:
                    peer.reply(outbound, 180, to_tag="attempt")
                    incoming.provisional = caller.response("INVITE", incoming.call_id, 180).text
                peer.reply(outbound, status, to_tag="attempt", body=_raw_sdp(42000) if status == 200 else "")
                peer.request("ACK", outbound_id)

            incoming.final = caller._receive(
                lambda message: (_sip_status(message) or 0) >= 200
                and _sip_cseq(message)[1] == "INVITE"
                and _header_value(message, "Call-ID") == incoming.call_id
            ).text
            assert _sip_status(incoming.final) == statuses[-1], incoming.final
            caller.ack(incoming)
            assert attempt_uris == [f"sip:service@127.0.0.1:{peer._port}" for peer in eligible[:len(statuses)]]

            if statuses[-1] == 200:
                _end_call_from_caller(caller, peer, incoming, outbound_id)
            terminated = routes_stub_server.wait_for_call_terminated(incoming.call_id)
            if statuses[-1] == 200:
                assert terminated["status"] == "Success", terminated
            else:
                assert terminated["status"] == "Failed", terminated
                assert terminated["failure_reason"] == f"callee rejected the call with {statuses[-1]}", terminated
            for peer in peers:
                peer.assert_no_request("INVITE", timeout_s=0.5)
            assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()
        finally:
            routes_stub_server.set_routes(initial_routes)


@pytest.mark.requires_stub
@pytest.mark.parametrize(
    "sbc_engine",
    [{"sip.health_probe": {"interval_s": 2, "timeout_ms": 500, "failure_threshold": 1, "success_threshold": 2}}],
    indirect=True, scope="function",
)
def test_b2bua_health_recovery(sbc_engine, ports, routes_stub_server, initial_routes):
    with ExitStack() as stack:
        caller, first, second = [
            stack.enter_context(closing(_RawSipPeer(ports.sbc_port))) for _ in range(3)
        ]
        targets = tuple(RouteTarget("sip", "127.0.0.1", peer._port, timeout_ms=10000) for peer in (first, second))
        try:
            start = len(sbc_engine.log_lines)
            routes_stub_server.push_routes([RouteRule("recovery", "service", 20, targets)])
            assert _wait_for_log(sbc_engine, "applied routing table", start)
            _wait_for_endpoint_health(
                sbc_engine, {first: None, second: 200},
                {first: "unknown -> down", second: "unknown -> up"}, start,
            )
            incoming = caller.invite()
            outbound = _answer_failover_attempt(caller, second, incoming)
            first.assert_no_request("INVITE")
            _end_call_from_caller(caller, second, incoming, _header_value(outbound.text, "Call-ID"))
            assert routes_stub_server.wait_for_call_terminated(incoming.call_id)["status"] == "Success"

            start = len(sbc_engine.log_lines)
            _wait_for_endpoint_health(
                sbc_engine, {first: 200, second: 200}, {first: "down -> up"}, start,
            )
            incoming = caller.invite()
            outbound = _answer_failover_attempt(caller, first, incoming)
            second.assert_no_request("INVITE")
            _end_call_from_caller(caller, first, incoming, _header_value(outbound.text, "Call-ID"))
            assert routes_stub_server.wait_for_call_terminated(incoming.call_id)["status"] == "Success"
            assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()
        finally:
            routes_stub_server.set_routes(initial_routes)


@pytest.mark.requires_stub
@pytest.mark.parametrize(
    "sbc_engine",
    [{"sip.health_probe": {"interval_s": 1, "timeout_ms": 500, "failure_threshold": 2}}],
    indirect=True, scope="function",
)
def test_b2bua_health_false_negative_sipp(
    sbc_engine, ports, routes_stub_server, initial_routes, render_scenario, run_sipp_pair,
):
    start = len(sbc_engine.log_lines)
    target = RouteTarget("sip", ports.local_ip, ports.callee_port, timeout_ms=10000)
    routes_stub_server.push_routes([RouteRule("false-negative", "service", 20, (target,))])
    assert _wait_for_log(sbc_engine, "applied routing table", start)

    def wait_until_down():
        assert _wait_for_log(
            sbc_engine, f"SIP target {ports.local_ip}:{ports.callee_port} health unknown -> down", start,
            timeout_s=8,
        ), sbc_engine.log_tail()

    try:
        caller = render_scenario("caller.xml.j2", scenario_name="false-negative-caller", holds_ms=[])
        callee = render_scenario(
            "callee.xml.j2", scenario_name="false-negative-callee", timed_probes=[], ignore_options=True,
        )
        messages = run_sipp_pair(
            caller, callee, answer_options=False, before_call=wait_until_down, trace_callee_messages=True,
        )
        assert "OPTIONS sip:" in messages, messages
        assert "INVITE sip:" in messages, messages
        assert not sbc_engine.has_error_logs(), sbc_engine.log_tail()
    finally:
        routes_stub_server.set_routes(initial_routes)
