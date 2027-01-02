import { MemoryRouter } from "react-router-dom";
import {
  act,
  cleanup,
  fireEvent,
  render,
  screen,
  within,
} from "@testing-library/react";
import { EngineDetailsPage } from "./EngineDetailsPage";
import { Provider } from "react-redux";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { store } from "@/store/store";
import { engineStatusApi } from "./api";
import { updateEngineBaselines } from "./useEngineStatus";
import { EngineConnectivityIndicator } from "./components/EngineConnectivityIndicator";
import type {
  EngineConnectivity,
  EngineStatus,
  EngineStatusCollection,
} from "./types";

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
let response: EngineStatusCollection;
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
  response = { engines: [structuredClone(online)] };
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
    <MemoryRouter>
      <Provider store={store}>
        {details ? <EngineDetailsPage /> : <EngineConnectivityIndicator />}
      </Provider>
    </MemoryRouter>,
  );
const label = async (text: string) => {
  await vi.waitFor(() =>
    expect(screen.getByRole("status").textContent).toBe(text),
  );
  if (text === "Online" || text === "Offline") {
    expect(screen.getByRole("status").className).toContain(
      text === "Online" ? "text-emerald-700" : "text-red-700",
    );
  }
};
const detail = (name: string) =>
  screen.getByText(name).nextElementSibling?.textContent;
const poll = async () => {
  await act(async () => {
    await vi.advanceTimersByTimeAsync(5000);
  });
};

describe("status collection API, details and persistent indicator", () => {
  it("unwraps the collection envelope and displays every field", async () => {
    mount(true);
    expect(screen.getByText("Loading engine status…")).toBeTruthy();
    await label("Online");
    expect(fetchMock.mock.calls.length).toBe(1);
    const request = (fetchMock.mock.calls as unknown as [Request][])[0][0];
    expect(request.url).toBe("http://localhost/api/engine/status");
    expect(request.method).toBe("GET");
    expect(screen.getByRole("heading", { name: "engine-01" })).toBeTruthy();
    expect(screen.getByText("0d 0h 20m 34s")).toBeTruthy();
    for (const [name, value] of Object.entries({
      "Active calls": "2",
      "Peak calls": "5",
      "Total calls": "12",
      "Registered users": "3",
      Version: "2",
      "Applied route version": "0",
    }))
      expect(detail(name)).toBe(value);
    expect(screen.queryByText(/Stale/)).toBeNull();
    expect(screen.queryByText(/last seen/i)).toBeNull();
    expect(
      engineStatusApi.endpoints.getEngineStatus.select()(store.getState()).data,
    ).toEqual(response);
  });

  it("renders mixed connectivity, independent metrics, zeros and unavailable values in stable order", async () => {
    const second = structuredClone(online);
    second.engine_status.engine_id = "engine-02";
    second.status = "offline";
    second.engine_status.uptime_seconds = 90;
    delete second.engine_status.metrics;
    delete second.engine_status.route_snapshot_version;
    response.engines[0].engine_status.metrics = {
      calls_active: 0,
      calls_peak: 0,
      calls_total: 0,
      registered_users: 0,
    };
    response.engines.unshift(second);
    mount(true);
    await vi.waitFor(() =>
      expect(
        screen.getAllByRole("heading", { level: 2 }).map((h) => h.textContent),
      ).toEqual(["engine-01", "engine-02"]),
    );
    const firstSection = screen.getByRole("region", {
      name: "Engine engine-01",
    });
    const secondSection = screen.getByRole("region", {
      name: "Engine engine-02",
    });
    expect(within(firstSection).getByRole("status").textContent).toBe("Online");
    expect(within(secondSection).getByRole("status").textContent).toBe(
      "Offline",
    );
    expect(within(firstSection).queryByText(/Stale/)).toBeNull();
    expect(
      within(secondSection).getByText("Stale — last reported values"),
    ).toBeTruthy();
    for (const name of [
      "Active calls",
      "Peak calls",
      "Total calls",
      "Registered users",
      "Applied route version",
    ]) {
      expect(
        within(firstSection).getByText(name).nextElementSibling?.textContent,
      ).toBe("0");
      expect(
        within(secondSection).getByText(name).nextElementSibling?.textContent,
      ).toBe("Unavailable");
    }
    await act(async () => {
      await vi.advanceTimersByTimeAsync(1000);
    });
    expect(within(firstSection).getByText("0d 0h 20m 35s")).toBeTruthy();
    expect(within(secondSection).getByText("0d 0h 1m 30s")).toBeTruthy();
    response.engines.reverse();
    await poll();
    expect(
      screen.getAllByRole("heading", { level: 2 }).map((h) => h.textContent),
    ).toEqual(["engine-01", "engine-02"]);
    expect(screen.getByRole("region", { name: "Engine engine-01" })).toBe(
      firstSection,
    );
    expect(screen.getByRole("region", { name: "Engine engine-02" })).toBe(
      secondSection,
    );
  });

  it("filters engine IDs, keeps the filter across polls and clears it", async () => {
    response.engines.push({
      ...structuredClone(online),
      status: "offline",
      engine_status: { ...structuredClone(heartbeat), engine_id: "engine-02" },
    });
    mount(true);
    await vi.waitFor(() =>
      expect(screen.getAllByRole("heading", { level: 2 })).toHaveLength(2),
    );
    expect(screen.queryByRole("searchbox")).toBeNull();
    const toggle = screen.getByRole("button", { name: "Filter by engine ID" });
    expect(toggle.getAttribute("aria-expanded")).toBe("false");
    fireEvent.click(toggle);
    expect(toggle.getAttribute("aria-expanded")).toBe("true");
    let input = screen.getByRole("searchbox", {
      name: "Filter by engine ID",
    });
    expect(document.activeElement).toBe(input);
    fireEvent.change(input, { target: { value: " ENGINE-02 " } });
    expect(
      screen.queryByRole("region", { name: "Engine engine-01" }),
    ).toBeNull();
    expect(
      screen.getByRole("region", { name: "Engine engine-02" }),
    ).toBeTruthy();
    fireEvent.click(toggle);
    expect(screen.queryByRole("searchbox")).toBeNull();
    expect(toggle.getAttribute("title")).toBe("Engine ID filter: ENGINE-02");
    expect(
      screen.queryByRole("region", { name: "Engine engine-01" }),
    ).toBeNull();
    fireEvent.click(toggle);
    input = screen.getByRole("searchbox", { name: "Filter by engine ID" });
    expect((input as HTMLInputElement).value).toBe(" ENGINE-02 ");
    response.engines[1].engine_status.metrics!.calls_total = 99;
    await poll();
    expect(detail("Total calls")).toBe("99");
    expect(
      screen.queryByRole("region", { name: "Engine engine-01" }),
    ).toBeNull();
    fireEvent.change(input, { target: { value: "missing" } });
    expect(screen.getByText("No engines match this engine ID.")).toBeTruthy();
    expect(screen.queryByText("No engines have reported yet.")).toBeNull();
    expect(screen.queryByLabelText("Engine metric details")).toBeNull();
    fireEvent.click(screen.getByRole("button", { name: "Clear filter" }));
    expect(
      screen
        .getAllByRole("heading", { level: 2 })
        .map((heading) => heading.textContent),
    ).toEqual(["engine-01", "engine-02"]);
    fireEvent.change(input, { target: { value: "engine-" } });
    expect(screen.getAllByRole("heading", { level: 2 })).toHaveLength(2);
    fireEvent.keyDown(input, { key: "Escape" });
    expect(screen.queryByRole("searchbox")).toBeNull();
    expect(toggle.getAttribute("aria-expanded")).toBe("false");
    expect(document.activeElement).toBe(toggle);
  });

  it("replaces missing fields and resets only the restarted engine's reported baseline", async () => {
    const second = structuredClone(online);
    second.engine_status = {
      ...second.engine_status,
      engine_id: "engine-02",
      boot_id: "boot-02",
      uptime_seconds: 100,
      metrics: {
        calls_active: 7,
        calls_peak: 8,
        calls_total: 50,
        registered_users: 6,
      },
    };
    response.engines.push(second);
    mount(true);
    await vi.waitFor(() =>
      expect(screen.getAllByText("Online")).toHaveLength(2),
    );
    const firstSection = screen.getByRole("region", {
      name: "Engine engine-01",
    });
    const secondSection = screen.getByRole("region", {
      name: "Engine engine-02",
    });
    expect(
      within(secondSection).getByText("Total calls").nextElementSibling
        ?.textContent,
    ).toBe("50");
    await act(async () => {
      await vi.advanceTimersByTimeAsync(1000);
    });
    expect(within(secondSection).getByText("0d 0h 1m 41s")).toBeTruthy();
    response.engines[0].engine_status = {
      ...heartbeat,
      boot_id: "new-boot",
      uptime_seconds: 0,
      state: "starting",
      metrics: {
        calls_active: 0,
        calls_peak: 0,
        calls_total: 0,
        registered_users: 0,
      },
    };
    delete response.engines[0].engine_status.route_snapshot_version;
    second.engine_status.uptime_seconds = 100;
    await act(async () => {
      await vi.advanceTimersByTimeAsync(4000);
    });
    await vi.waitFor(() =>
      expect(within(firstSection).getByText("0d 0h 0m 0s")).toBeTruthy(),
    );
    expect(within(secondSection).getByText("0d 0h 1m 45s")).toBeTruthy();
    expect(
      within(firstSection).getByText("Total calls").nextElementSibling
        ?.textContent,
    ).toBe("0");
    expect(
      within(firstSection).getByText("Applied route version").nextElementSibling
        ?.textContent,
    ).toBe("Unavailable");
    expect(
      within(secondSection).getByText("Total calls").nextElementSibling
        ?.textContent,
    ).toBe("50");
    await act(async () => {
      await vi.advanceTimersByTimeAsync(1000);
    });
    expect(within(firstSection).getByText("0d 0h 0m 1s")).toBeTruthy();
    expect(within(secondSection).getByText("0d 0h 1m 46s")).toBeTruthy();
  });

  it("shows an empty state initially and clears details after backend restart", async () => {
    response = { engines: [] };
    mount(true);
    await vi.waitFor(() =>
      expect(screen.getByText("No engines have reported yet.")).toBeTruthy(),
    );
    expect(screen.queryByLabelText("Engine metric details")).toBeNull();
    response = { engines: [structuredClone(online)] };
    await poll();
    await label("Online");
    response = { engines: [] };
    await poll();
    expect(screen.getByText("No engines have reported yet.")).toBeTruthy();
    expect(screen.queryByText("engine-01")).toBeNull();
  });

  it.each(["http", "network"] as const)(
    "shows only the error panel during %s failure and pending retry",
    async (kind) => {
      mount(true);
      await label("Online");
      failure = kind;
      await poll();
      await vi.waitFor(() => expect(screen.getByRole("alert")).toBeTruthy());
      expect(screen.queryByLabelText("Engine metric details")).toBeNull();
      expect(screen.queryByRole("heading", { name: "engine-01" })).toBeNull();
      expect(screen.getByRole("alert").textContent).toBe(
        kind === "http"
          ? "Backend unavailable"
          : "Failed to establish HTTP connection to control plane backend",
      );
      expect(screen.getByRole("alert").className).toContain("border-dashed");
      expect(screen.queryByText(/Stale/)).toBeNull();
      expect(screen.queryByText("Total calls")).toBeNull();
      expect(screen.queryByText("Last uptime")).toBeNull();
      let finishRequest!: (value: Response) => void;
      fetchMock.mockImplementationOnce(
        () =>
          new Promise<Response>((resolve) => {
            finishRequest = resolve;
          }),
      );
      await poll();
      expect(
        engineStatusApi.endpoints.getEngineStatus.select()(store.getState())
          .status,
      ).toBe("pending");
      await vi.waitFor(() => expect(screen.getByRole("alert")).toBeTruthy());
      expect(screen.queryByLabelText("Engine metric details")).toBeNull();
      expect(screen.queryByRole("heading", { name: "engine-01" })).toBeNull();
      expect(screen.queryByText("Total calls")).toBeNull();
      expect(screen.queryByText("Last uptime")).toBeNull();
      await act(async () => {
        finishRequest(
          new Response(JSON.stringify({ success: true, data: response }), {
            status: 200,
            headers: { "Content-Type": "application/json" },
          }),
        );
      });
      await label("Online");
      expect(detail("Total calls")).toBe("12");
      expect(screen.queryByRole("alert")).toBeNull();
      expect(screen.queryByText(/Stale/)).toBeNull();
    },
  );

  it.each(["http", "network"] as const)(
    "shows unavailable without inventing offline engines on initial %s failure",
    async (kind) => {
      failure = kind;
      mount(true);
      await vi.waitFor(() => expect(screen.getByRole("alert")).toBeTruthy());
      expect(screen.queryByLabelText("Engine metric details")).toBeNull();
      expect(screen.queryByText("No engines have reported yet.")).toBeNull();
    },
  );

  it("runs an uptime timer only while Details is mounted and keeps header polling", async () => {
    const setInterval = vi.spyOn(window, "setInterval");
    const clearInterval = vi.spyOn(window, "clearInterval");
    const uptimeTimers = () =>
      setInterval.mock.calls.flatMap((call, index) =>
        call[1] === 1000 ? [setInterval.mock.results[index].value] : [],
      );
    try {
      const header = mount();
      await label("1 engine online · 0 engines offline");
      expect(uptimeTimers()).toHaveLength(0);

      const details = mount(true);
      await vi.waitFor(() => expect(uptimeTimers()).toHaveLength(1));
      const timer = uptimeTimers()[0];
      await act(async () => {
        await vi.advanceTimersByTimeAsync(1000);
      });
      expect(detail("Uptime")).toBe("0d 0h 20m 35s");

      details.unmount();
      expect(clearInterval).toHaveBeenCalledWith(timer);
      const requests = fetchMock.mock.calls.length;
      response.engines[0].status = "offline";
      await poll();
      await label("0 engines online · 1 engine offline");
      expect(fetchMock.mock.calls.length).toBe(requests + 1);
      expect(uptimeTimers()).toHaveLength(1);
      header.unmount();
    } finally {
      setInterval.mockRestore();
      clearInterval.mockRestore();
    }
  });

  it("shares one polling cache between header counts and page uptime, then stops on unmount", async () => {
    const view = render(
      <MemoryRouter>
        <Provider store={store}>
          <EngineConnectivityIndicator />
          <EngineDetailsPage />
        </Provider>
      </MemoryRouter>,
    );
    await vi.waitFor(() =>
      expect(
        within(screen.getByLabelText("Engine connectivity")).getByRole("status")
          .textContent,
      ).toBe("1 engine online · 0 engines offline"),
    );
    expect(fetchMock.mock.calls.length).toBe(1);
    await act(async () => {
      await vi.advanceTimersByTimeAsync(1000);
    });
    expect(screen.getAllByText("0d 0h 20m 35s")).toHaveLength(1);
    await act(async () => {
      await vi.advanceTimersByTimeAsync(4000);
    });
    await vi.waitFor(() => expect(fetchMock.mock.calls.length).toBe(2));
    expect(screen.getAllByText("0d 0h 20m 39s")).toHaveLength(1);
    view.unmount();
    await poll();
    expect(fetchMock.mock.calls.length).toBe(2);
  });

  it("summarizes multiple engines in the compact header without selecting an arbitrary uptime", async () => {
    response.engines.push({
      ...structuredClone(online),
      status: "offline",
      engine_status: { ...heartbeat, engine_id: "engine-02" },
    });
    mount();
    await label("1 engine online · 1 engine offline");
    expect(screen.queryByText(/Uptime/)).toBeNull();
    expect(screen.queryByText("Active calls")).toBeNull();
  });

  it.each([0, 1, 3])(
    "shows counts without uptime for %s known engines",
    async (count) => {
      response.engines = Array.from({ length: count }, (_, index) => ({
        ...structuredClone(online),
        engine_status: { ...heartbeat, engine_id: `engine-${index}` },
      }));
      mount();
      await vi.waitFor(() =>
        expect(screen.getByRole("status").textContent).toBe(
          count === 0
            ? "No engines reported"
            : `${count} ${count === 1 ? "engine" : "engines"} online · 0 engines offline`,
        ),
      );
      expect(screen.queryByText(/uptime/i)).toBeNull();
      expect(screen.queryByText(/\d+d \d+h/)).toBeNull();
      response.engines.forEach((engine) => {
        engine.status = "offline";
      });
      await poll();
      await vi.waitFor(() =>
        expect(screen.getByRole("status").textContent).toBe(
          count === 0
            ? "No engines reported"
            : `0 engines online · ${count} ${count === 1 ? "engine" : "engines"} offline`,
        ),
      );
      failure = "http";
      await poll();
      await label("Status unavailable");
      expect(screen.getByTitle("Backend unavailable")).toBeTruthy();
      expect(screen.queryByText(/uptime/i)).toBeNull();
    },
  );

  it.each([
    {
      onlineCount: 0,
      offlineCount: 0,
      dot: "bg-gray-400",
      onlineColor: "text-muted-foreground",
      offlineColor: "text-muted-foreground",
    },
    {
      onlineCount: 2,
      offlineCount: 0,
      dot: "bg-emerald-500",
      onlineColor: "text-emerald-700",
      offlineColor: "text-emerald-700",
    },
    {
      onlineCount: 1,
      offlineCount: 1,
      dot: "bg-amber-500",
      onlineColor: "text-emerald-700",
      offlineColor: "text-red-700",
    },
    {
      onlineCount: 0,
      offlineCount: 2,
      dot: "bg-red-500",
      onlineColor: "text-red-700",
      offlineColor: "text-red-700",
    },
  ])(
    "colors header for $onlineCount online and $offlineCount offline engines",
    async ({ onlineCount, offlineCount, dot, onlineColor, offlineColor }) => {
      response.engines = Array.from(
        { length: onlineCount + offlineCount },
        (_, index) => ({
          ...structuredClone(online),
          status: index < onlineCount ? "online" : "offline",
          engine_status: { ...heartbeat, engine_id: `engine-${index}` },
        }),
      );
      mount();
      const onlineLabel = `${onlineCount} ${onlineCount === 1 ? "engine" : "engines"} online`;
      const offlineLabel = `${offlineCount} ${offlineCount === 1 ? "engine" : "engines"} offline`;
      if (onlineCount + offlineCount === 0) {
        await label("No engines reported");
      } else {
        await vi.waitFor(() =>
          expect(screen.getByText(onlineLabel)).toBeTruthy(),
        );
        expect(screen.getByText(onlineLabel).className).toContain(onlineColor);
        expect(screen.getByText(offlineLabel).className).toContain(
          offlineColor,
        );
      }
      expect(
        screen.getByRole("status").querySelector('[aria-hidden="true"]')
          ?.className,
      ).toContain(dot);
      failure = "http";
      await poll();
      await label("Status unavailable");
      expect(
        screen.getByRole("status").querySelector('[aria-hidden="true"]')
          ?.className,
      ).toContain("bg-gray-400");
    },
  );

  it.each(["http", "network"] as const)(
    "keeps the header unavailable during a pending %s retry and links to details",
    async (kind) => {
      mount();
      await label("1 engine online · 0 engines offline");
      expect(
        screen
          .getByRole("link", { name: "Engine connectivity" })
          .getAttribute("href"),
      ).toBe("/engine-details");
      failure = kind;
      await poll();
      await label("Status unavailable");
      let finishRequest!: (value: Response) => void;
      fetchMock.mockImplementationOnce(
        () =>
          new Promise<Response>((resolve) => {
            finishRequest = resolve;
          }),
      );
      await poll();
      expect(
        engineStatusApi.endpoints.getEngineStatus.select()(store.getState())
          .status,
      ).toBe("pending");
      await label("Status unavailable");
      expect(screen.queryByText("1 engine online")).toBeNull();
      expect(
        screen.getByRole("status").querySelector('[aria-hidden="true"]')
          ?.className,
      ).toContain("bg-gray-400");
      await act(async () => {
        finishRequest(
          new Response(JSON.stringify({ success: true, data: response }), {
            status: 200,
            headers: { "Content-Type": "application/json" },
          }),
        );
      });
      await label("1 engine online · 0 engines offline");
    },
  );

  it("preserves repeated heartbeats while ticking through day rollover", async () => {
    response.engines[0].engine_status.uptime_seconds = 86399;
    mount(true);
    await label("Online");
    expect(screen.getByText("0d 23h 59m 59s")).toBeTruthy();
    await act(async () => {
      await vi.advanceTimersByTimeAsync(1000);
    });
    expect(screen.getByText("1d 0h 0m 0s")).toBeTruthy();
    await act(async () => {
      await vi.advanceTimersByTimeAsync(4000);
    });
    await vi.waitFor(() =>
      expect(screen.getByText("1d 0h 0m 4s")).toBeTruthy(),
    );
  });

  it("ticks when details mount with an already cached heartbeat", async () => {
    const header = mount();
    await label("1 engine online · 0 engines offline");
    header.unmount();
    mount(true);
    await label("Online");
    await act(async () => {
      await vi.advanceTimersByTimeAsync(1000);
    });
    expect(detail("Uptime")).toBe("0d 0h 20m 35s");
  });

  it("synchronizes fresh heartbeats without moving backward within a boot", async () => {
    mount(true);
    await label("Online");
    await poll();
    expect(detail("Uptime")).toBe("0d 0h 20m 39s");
    response.engines[0].last_seen_at = "2026-12-29T10:00:05.000Z";
    response.engines[0].engine_status.uptime_seconds = 1236;
    await poll();
    expect(detail("Uptime")).toBe("0d 0h 20m 44s");
    response.engines[0].last_seen_at = "2026-12-29T10:00:10.000Z";
    response.engines[0].engine_status.uptime_seconds = 1260;
    await poll();
    expect(detail("Uptime")).toBe("0d 0h 21m 0s");
    await poll();
    expect(detail("Uptime")).toBe("0d 0h 21m 5s");
  });

  it("freezes offline uptime independently and resumes after recovery", async () => {
    mount(true);
    await label("Online");
    response.engines[0].status = "offline";
    await poll();
    await label("Offline");
    expect(detail("Last uptime")).toBe("0d 0h 20m 34s");
    await act(async () => {
      await vi.advanceTimersByTimeAsync(2000);
    });
    expect(detail("Last uptime")).toBe("0d 0h 20m 34s");
    response.engines[0].status = "online";
    response.engines[0].last_seen_at = "2026-12-29T10:00:10.000Z";
    response.engines[0].engine_status.uptime_seconds = 1244;
    await act(async () => {
      await vi.advanceTimersByTimeAsync(3000);
    });
    await label("Online");
    expect(detail("Uptime")).toBe("0d 0h 20m 44s");
    await act(async () => {
      await vi.advanceTimersByTimeAsync(1000);
    });
    expect(detail("Uptime")).toBe("0d 0h 20m 45s");
  });
});

describe("per-engine uptime baselines", () => {
  it("initializes from reported uptime and preserves unchanged heartbeats", () => {
    const engines = [structuredClone(online)];
    const initial = updateEngineBaselines(new Map(), engines, 1000);
    expect(initial.get(heartbeat.engine_id)).toEqual({
      bootId: heartbeat.boot_id,
      lastSeenAt: online.last_seen_at,
      online: true,
      seconds: 1234,
      startedAt: 1000,
    });
    const repeated = updateEngineBaselines(
      initial,
      structuredClone(engines),
      6000,
    );
    expect(repeated).not.toBe(initial);
    expect(repeated.get(heartbeat.engine_id)).toBe(
      initial.get(heartbeat.engine_id),
    );
    expect(initial.get(heartbeat.engine_id)?.startedAt).toBe(1000);
  });

  it.each([
    { reported: 1236, expected: 1239.5 },
    { reported: 1260, expected: 1260 },
  ])(
    "synchronizes fresh uptime $reported to $expected",
    ({ reported, expected }) => {
      const engine = structuredClone(online);
      const initial = updateEngineBaselines(new Map(), [engine], 1000);
      engine.last_seen_at = "2026-12-29T10:00:05.000Z";
      engine.engine_status.uptime_seconds = reported;
      const updated = updateEngineBaselines(initial, [engine], 6500);
      expect(updated.get(heartbeat.engine_id)).toEqual({
        bootId: heartbeat.boot_id,
        lastSeenAt: engine.last_seen_at,
        online: true,
        seconds: expected,
        startedAt: 6500,
      });
      expect(initial.get(heartbeat.engine_id)?.seconds).toBe(1234);
    },
  );

  it("resets to zero on restart even when heartbeat time is unchanged", () => {
    const engine = structuredClone(online);
    const initial = updateEngineBaselines(new Map(), [engine], 1000);
    engine.engine_status.boot_id = "new-boot";
    engine.engine_status.uptime_seconds = 0;
    const restarted = updateEngineBaselines(initial, [engine], 6000);
    expect(restarted.get(heartbeat.engine_id)).toEqual({
      bootId: "new-boot",
      lastSeenAt: online.last_seen_at,
      online: true,
      seconds: 0,
      startedAt: 6000,
    });
    expect(initial.get(heartbeat.engine_id)?.bootId).toBe(heartbeat.boot_id);
  });

  it("keeps engines independent across fresh heartbeats, restarts and reordering", () => {
    const first = structuredClone(online);
    const second = structuredClone(online);
    second.engine_status.engine_id = "engine-02";
    second.engine_status.uptime_seconds = 100;
    const initial = updateEngineBaselines(new Map(), [first, second], 1000);
    first.last_seen_at = "2026-12-29T10:00:05.000Z";
    first.engine_status.uptime_seconds = 1240;
    const fresh = updateEngineBaselines(initial, [second, first], 6000);
    expect(fresh.get(first.engine_status.engine_id)?.seconds).toBe(1240);
    expect(fresh.get(second.engine_status.engine_id)).toBe(
      initial.get(second.engine_status.engine_id),
    );
    first.engine_status.boot_id = "new-boot";
    first.engine_status.uptime_seconds = 0;
    const restarted = updateEngineBaselines(fresh, [first, second], 11000);
    expect(restarted.get(first.engine_status.engine_id)?.seconds).toBe(0);
    expect(restarted.get(second.engine_status.engine_id)).toBe(
      initial.get(second.engine_status.engine_id),
    );
    expect(initial.get(second.engine_status.engine_id)).toMatchObject({
      seconds: 100,
      startedAt: 1000,
    });
  });

  it("freezes offline baselines and excludes offline elapsed time on recovery", () => {
    const engine = structuredClone(online);
    const initial = updateEngineBaselines(new Map(), [engine], 1000);
    engine.status = "offline";
    const offline = updateEngineBaselines(initial, [engine], 6000);
    expect(offline.get(heartbeat.engine_id)).toMatchObject({
      online: false,
      seconds: 1234,
      startedAt: 6000,
    });
    const repeated = updateEngineBaselines(offline, [engine], 11000);
    expect(repeated.get(heartbeat.engine_id)).toBe(
      offline.get(heartbeat.engine_id),
    );
    engine.status = "online";
    const recovered = updateEngineBaselines(repeated, [engine], 16000);
    expect(recovered.get(heartbeat.engine_id)).toMatchObject({
      online: true,
      seconds: 1234,
      startedAt: 16000,
    });
  });

  it("drops absent engines without changing previous baselines", () => {
    const initial = updateEngineBaselines(new Map(), [online], 1000);
    expect(updateEngineBaselines(initial, [], 6000).size).toBe(0);
    expect(initial.size).toBe(1);
  });
});
