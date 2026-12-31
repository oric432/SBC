import { act, cleanup, render, screen, within } from "@testing-library/react";
import { EngineDetailsPage } from "./EngineDetailsPage";
import { Provider } from "react-redux";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { store } from "@/store/store";
import { engineStatusApi } from "./api";
import { EngineConnectivityIndicator } from "./components/EngineConnectivityIndicator";
import type { EngineConnectivity, EngineStatus } from "./types";

const heartbeat: EngineStatus = {
    engine_id: "engine-01",
    boot_id: "boot-01",
    version: "2",
    uptime_seconds: 1234,
    state: "ready",
    route_snapshot_version: 0,
    metrics: {
        calls_active: 2,
        calls_peak: 5,
        calls_total: 12,
        registered_users: 3,
    },
};
const online: EngineConnectivity = {
    status: "online",
    last_seen_at: "2026-12-29T10:00:00.000Z",
    engine_status: heartbeat,
};
const NativeRequest = globalThis.Request;
let response: EngineConnectivity;
let failure: "http" | "network" | undefined;
const fetchMock = vi.fn(async () => {
    if (failure === "network") throw new TypeError("Failed to fetch");
    return new Response(
        JSON.stringify(
            failure === "http"
                ? { success: false, error: { message: "Backend unavailable" } }
                : { success: true, data: response },
        ),
        {
            status: failure ? 503 : 200,
            headers: { "Content-Type": "application/json" },
        },
    );
});

beforeEach(() => {
    vi.useFakeTimers();
    response = structuredClone(online);
    failure = undefined;
    vi.stubGlobal(
        "Request",
        class extends NativeRequest {
            constructor(input: RequestInfo | URL, init?: RequestInit) {
                super(
                    typeof input === "string"
                        ? new URL(input, "http://localhost").href
                        : input,
                    // Mock fetch never consumes signals; jsdom signals are incompatible with Node Request.
                    { ...init, signal: undefined },
                );
            }
        },
    );
    vi.stubGlobal("fetch", fetchMock);
});
afterEach(() => {
    cleanup();
    store.dispatch(engineStatusApi.util.resetApiState());
    vi.useRealTimers();
    vi.unstubAllGlobals();
});
const mount = (details = false) =>
    render(
        <Provider store={store}>
            {details ? <EngineDetailsPage /> : <EngineConnectivityIndicator />}
        </Provider>,
    );
const label = async (text: string) => {
    await vi.waitFor(() =>
        expect(screen.getByRole("status").textContent).toBe(text),
    );
    expect(screen.getByRole("status").className).toContain(
        text === "Online" ? "text-emerald-700" : "text-red-700",
    );
};
const detail = (name: string) =>
    screen.getByText(name).nextElementSibling?.textContent;
const poll = async () => {
    await act(async () => {
        await vi.advanceTimersByTimeAsync(5000);
    });
};

describe("status API and persistent indicator", () => {
    it.each([false, true])(
        "keeps failed status stable during retry (details: %s)",
        async (details) => {
            mount(details);
            await label("Online");
            failure = "http";
            await poll();
            if (details) {
                expect(screen.getByRole("alert").textContent).toBe(
                    "Backend unavailable",
                );
                expect(
                    screen.queryByLabelText("Engine metric details"),
                ).toBeNull();
            } else await label("Offline");

            let finishRequest!: (response: Response) => void;
            fetchMock.mockImplementationOnce(
                () =>
                    new Promise<Response>((resolve) => {
                        finishRequest = resolve;
                    }),
            );
            await poll();
            expect(
                engineStatusApi.endpoints.getEngineStatus.select()(
                    store.getState(),
                ).status,
            ).toBe("pending");
            if (!details) await label("Offline");
            expect(
                details
                    ? screen.getByText("Backend unavailable")
                    : screen.getByTitle("Backend unavailable"),
            ).toBeTruthy();
            if (details) {
                expect(
                    screen.queryByLabelText("Engine metric details"),
                ).toBeNull();
                expect(screen.queryByText(/Stale/)).toBeNull();
            } else expect(screen.getByText(/Last uptime/)).toBeTruthy();

            await act(async () => {
                finishRequest(
                    new Response(
                        JSON.stringify({ success: true, data: online }),
                        {
                            status: 200,
                            headers: { "Content-Type": "application/json" },
                        },
                    ),
                );
            });
            await label("Online");
            expect(screen.queryByTitle("Backend unavailable")).toBeNull();
        },
    );

    it.each([false, true])(
        "uses standard connection error panel (cached details: %s)",
        async (cached) => {
            if (!cached) failure = "network";
            const view = mount(true);
            if (cached) {
                await label("Online");
                failure = "network";
                await poll();
            }
            await vi.waitFor(() =>
                expect(screen.getByRole("alert").textContent).toBe(
                    "Failed to establish HTTP connection to control plane backend",
                ),
            );
            expect(screen.getByRole("alert").className).toContain(
                "border-dashed",
            );
            expect(screen.getByRole("alert").className).toContain(
                "text-destructive",
            );
            expect(screen.queryByLabelText("Engine metric details")).toBeNull();
            expect(screen.queryByText(/Stale/)).toBeNull();
            const markup = view.container.innerHTML;
            await poll();
            expect(view.container.innerHTML).toBe(markup);
            failure = undefined;
            await poll();
            await label("Online");
            expect(screen.queryByRole("alert")).toBeNull();
            expect(detail("Total calls")).toBe("12");
        },
    );

    it("loads, unwraps the API envelope and displays metric details", async () => {
        mount(true);
        expect(screen.getByRole("status").textContent).toBe("Offline");
        await label("Online");
        expect(fetchMock.mock.calls.length).toBe(1);
        const request = (fetchMock.mock.calls as unknown as [Request][])[0][0];
        expect(request.url).toBe("http://localhost/api/engine/status");
        expect(request.method).toBe("GET");
        expect(screen.getByText("0d 0h 20m 34s")).toBeTruthy();
        expect(detail("Active calls")).toBe("2");
        expect(detail("Peak calls")).toBe("5");
        expect(detail("Total calls")).toBe("12");
        expect(detail("Registered users")).toBe("3");
        expect(detail("Version")).toBe("2");
        expect(detail("Applied route version")).toBe("0");
        expect(screen.queryByText(/Stale/)).toBeNull();
        expect(screen.queryByText(/last seen/i)).toBeNull();
        expect(screen.queryByText(online.last_seen_at!)).toBeNull();
        expect(
            engineStatusApi.endpoints.getEngineStatus.select()(store.getState())
                .data,
        ).toEqual(online);
    });

    it("distinguishes zero metrics from unavailable values", async () => {
        response.engine_status!.metrics = {
            calls_active: 0,
            calls_peak: 0,
            calls_total: 0,
            registered_users: 0,
        };
        mount(true);
        await label("Online");
        for (const name of [
            "Active calls",
            "Peak calls",
            "Total calls",
            "Registered users",
            "Applied route version",
        ]) {
            expect(detail(name)).toBe("0");
        }
        delete response.engine_status!.metrics;
        delete response.engine_status!.route_snapshot_version;
        await poll();
        await vi.waitFor(() =>
            expect(detail("Active calls")).toBe("Unavailable"),
        );
        for (const name of [
            "Peak calls",
            "Total calls",
            "Registered users",
            "Applied route version",
        ]) {
            expect(detail(name)).toBe("Unavailable");
        }
    });

    it.each(["offline", "error"] as const)(
        "labels retained details stale during %s and replaces them after restart",
        async (state) => {
            mount(true);
            await label("Online");
            if (state === "offline") response.status = "offline";
            else failure = "http";
            await poll();
            if (state === "error") {
                expect(screen.getByRole("alert").textContent).toBe(
                    "Backend unavailable",
                );
                expect(
                    screen.queryByLabelText("Engine metric details"),
                ).toBeNull();
            } else {
                await label("Offline");
                expect(
                    screen.getByText("Stale — last reported values"),
                ).toBeTruthy();
                expect(detail("Total calls")).toBe("12");
                expect(detail("Applied route version")).toBe("0");
            }
            response = {
                ...online,
                engine_status: {
                    ...heartbeat,
                    boot_id: "new-boot",
                    uptime_seconds: 0,
                    metrics: {
                        calls_active: 0,
                        calls_peak: 0,
                        calls_total: 0,
                        registered_users: 0,
                    },
                },
            };
            delete response.engine_status!.route_snapshot_version;
            failure = undefined;
            await poll();
            await label("Online");
            expect(screen.queryByText(/Stale/)).toBeNull();
            expect(detail("Total calls")).toBe("0");
            expect(detail("Applied route version")).toBe("Unavailable");
            response = {
                status: "unknown",
                last_seen_at: null,
                engine_status: null,
            };
            await poll();
            await label("Offline");
            expect(
                within(
                    screen.getByLabelText("Engine metric details"),
                ).getAllByText("Unavailable"),
            ).toHaveLength(7);
            expect(screen.queryByText(/Stale/)).toBeNull();
        },
    );

    it("shares polling and synchronized uptime between header and page", async () => {
        const view = render(
            <Provider store={store}>
                <EngineConnectivityIndicator />
                <EngineDetailsPage />
            </Provider>,
        );
        await vi.waitFor(() =>
            expect(screen.getAllByText("Online")).toHaveLength(2),
        );
        expect(fetchMock.mock.calls.length).toBe(1);
        await act(async () => {
            await vi.advanceTimersByTimeAsync(1000);
        });
        expect(screen.getAllByText("0d 0h 20m 35s")).toHaveLength(2);
        await act(async () => {
            await vi.advanceTimersByTimeAsync(4000);
        });
        await vi.waitFor(() => expect(fetchMock.mock.calls.length).toBe(2));
        expect(screen.getAllByText("0d 0h 20m 34s")).toHaveLength(2);
        view.unmount();
        await poll();
        expect(fetchMock.mock.calls.length).toBe(2);
    });

    it("keeps metric details out of the compact header", async () => {
        mount();
        await label("Online");
        expect(screen.queryByText("Active calls")).toBeNull();
        expect(screen.queryByText("Engine details")).toBeNull();
    });

    it("shows starting with zero uptime before becoming ready", async () => {
        response.engine_status = {
            ...heartbeat,
            state: "starting",
            uptime_seconds: 0,
        };
        delete response.engine_status.route_snapshot_version;
        mount();
        await label("Online");
        expect(screen.getByText("0d 0h 0m 0s")).toBeTruthy();
        response = online;
        await poll();
        await label("Online");
    });

    it("simulates online → offline → recovery through five-second polls", async () => {
        mount();
        await label("Online");
        response = { ...online, status: "offline" };
        await poll();
        await label("Offline");
        expect(screen.getByText(/Last uptime/)).toBeTruthy();
        response = {
            ...online,
            engine_status: {
                ...heartbeat,
                boot_id: "restarted",
                uptime_seconds: 1,
            },
        };
        await poll();
        await label("Online");
        expect(screen.getByText("0d 0h 0m 1s")).toBeTruthy();
    });

    it.each(["http", "network"] as const)(
        "reports %s backend failure despite cached online data, then recovers",
        async (kind) => {
            mount();
            await label("Online");
            failure = kind;
            await poll();
            await label("Offline");
            expect(screen.getByRole("status").className).toContain(
                "text-red-700",
            );
            expect(screen.getByText(/Last uptime/)).toBeTruthy();
            expect(
                screen.getByTitle(
                    kind === "http"
                        ? "Backend unavailable"
                        : "Failed to establish HTTP connection to control plane backend",
                ),
            ).toBeTruthy();
            failure = undefined;
            await poll();
            await label("Online");
        },
    );

    it("shows offline for unknown status and a subsequent backend failure", async () => {
        response = {
            status: "unknown",
            last_seen_at: null,
            engine_status: null,
        };
        mount();
        await vi.waitFor(() =>
            expect(
                engineStatusApi.endpoints.getEngineStatus.select()(
                    store.getState(),
                ).isSuccess,
            ).toBe(true),
        );
        await label("Offline");
        expect(screen.queryByText(/Uptime/)).toBeNull();
        failure = "http";
        await poll();
        await label("Offline");
        expect(screen.getByTitle("Backend unavailable")).toBeTruthy();
    });

    it.each(["http", "network"] as const)(
        "shows offline when the first request fails with %s",
        async (kind) => {
            failure = kind;
            mount();
            await vi.waitFor(() =>
                expect(
                    engineStatusApi.endpoints.getEngineStatus.select()(
                        store.getState(),
                    ).isError,
                ).toBe(true),
            );
            await label("Offline");
            expect(screen.getByRole("status").className).toContain(
                "text-red-700",
            );
            expect(screen.queryByText(/Version 2/)).toBeNull();
            expect(screen.queryByText(/Uptime/)).toBeNull();
        },
    );

    it("formats uptime across days, hours, minutes, and seconds", async () => {
        response.engine_status!.uptime_seconds = 93784;
        mount();
        await label("Online");
        expect(screen.getByText("1d 2h 3m 4s")).toBeTruthy();
    });

    it("ticks each second and resynchronizes even when the snapshot is unchanged", async () => {
        mount();
        await label("Online");
        await act(async () => {
            await vi.advanceTimersByTimeAsync(1000);
        });
        expect(screen.getByText("0d 0h 20m 35s")).toBeTruthy();
        await act(async () => {
            await vi.advanceTimersByTimeAsync(3000);
        });
        expect(screen.getByText("0d 0h 20m 38s")).toBeTruthy();
        await act(async () => {
            await vi.advanceTimersByTimeAsync(1000);
        });
        await vi.waitFor(() =>
            expect(screen.getByText("0d 0h 20m 34s")).toBeTruthy(),
        );
        await act(async () => {
            await vi.advanceTimersByTimeAsync(1000);
        });
        expect(screen.getByText("0d 0h 20m 35s")).toBeTruthy();
    });

    it("rolls over seconds, minutes, hours and days", async () => {
        response.engine_status!.uptime_seconds = 86399;
        mount();
        await label("Online");
        expect(screen.getByText("0d 23h 59m 59s")).toBeTruthy();
        await act(async () => {
            await vi.advanceTimersByTimeAsync(1000);
        });
        expect(screen.getByText("1d 0h 0m 0s")).toBeTruthy();
    });

    it.each(["offline", "error"] as const)(
        "freezes last reported uptime during %s and resumes after recovery",
        async (state) => {
            mount();
            await label("Online");
            if (state === "offline")
                response = { ...online, status: "offline" };
            else failure = "http";
            await poll();
            await label("Offline");
            expect(screen.getByText("0d 0h 20m 34s")).toBeTruthy();
            await act(async () => {
                await vi.advanceTimersByTimeAsync(2000);
            });
            expect(screen.getByText("0d 0h 20m 34s")).toBeTruthy();
            response = {
                ...online,
                engine_status: {
                    ...heartbeat,
                    boot_id: "new-boot",
                    uptime_seconds: 10,
                },
            };
            failure = undefined;
            await act(async () => {
                await vi.advanceTimersByTimeAsync(3000);
            });
            await label("Online");
            expect(screen.getByText("0d 0h 0m 10s")).toBeTruthy();
            await act(async () => {
                await vi.advanceTimersByTimeAsync(1000);
            });
            expect(screen.getByText("0d 0h 0m 11s")).toBeTruthy();
        },
    );

    it("stops polling when unmounted", async () => {
        const view = mount();
        await label("Online");
        view.unmount();
        const count = fetchMock.mock.calls.length;
        await poll();
        expect(fetchMock.mock.calls.length).toBe(count);
    });
});
