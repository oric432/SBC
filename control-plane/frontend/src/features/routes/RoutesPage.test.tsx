import { cleanup, render, screen } from "@testing-library/react";
import { afterEach, expect, it, vi } from "vitest";
import { RoutesPage } from "./RoutesPage";
import { getApiErrorMessage } from "@/lib/api";

const mocks = vi.hoisted(() => ({
  routes: {
    data: { version: 1, routes: [{ id: "sample" }] },
    isLoading: false,
    isError: false,
    error: undefined as unknown,
  },
  warnings: {
    isError: true,
    currentData: undefined as
      undefined | { version: number; shadowed_rule_ids: string[] },
  },
}));
vi.mock("./api", () => ({
  useGetRoutesQuery: () => mocks.routes,
  useGetRouteWarningsQuery: () => mocks.warnings,
}));
vi.mock("./components/RouteTable", () => ({
  RouteTable: ({ shadowedRuleIds }: { shadowedRuleIds?: Set<string> }) => (
    <div>Route table {shadowedRuleIds?.has("sample") ? "Shadowed" : ""}</div>
  ),
}));
vi.mock("./components/RouteTestDialog", () => ({
  RouteTestDialog: () => <button>Test a number</button>,
}));
vi.mock("./components/RouteFormDialog", () => ({
  RouteFormDialog: () => null,
}));
vi.mock("./components/DeleteRouteAlert", () => ({
  DeleteRouteAlert: () => null,
}));
afterEach(() => {
  cleanup();
  mocks.routes.isError = false;
  mocks.routes.error = undefined;
  mocks.warnings.isError = true;
  mocks.warnings.currentData = undefined;
});

it("keeps the route table usable without a simulator outage banner", () => {
  render(<RoutesPage />);
  expect(screen.getByText("Route table")).toBeTruthy();
  expect(screen.getByRole("button", { name: /Add route/ })).toBeTruthy();
  expect(screen.queryByText(/Shadow warnings unavailable/)).toBeNull();
  expect(screen.queryByRole("button", { name: "Retry" })).toBeNull();
});

it("still shows shadowed routes when optional diagnostics succeed", () => {
  mocks.warnings.isError = false;
  mocks.warnings.currentData = { version: 1, shadowed_rule_ids: ["sample"] };
  render(<RoutesPage />);
  expect(screen.getByText("Route table Shadowed")).toBeTruthy();
});

it("still displays failures when loading the actual route table", () => {
  mocks.routes.isError = true;
  mocks.routes.error = { status: "FETCH_ERROR" };
  render(<RoutesPage />);
  expect(
    screen.getByText(
      "Failed to establish HTTP connection to control plane backend",
    ),
  ).toBeTruthy();
});

it.each([
  { status: "FETCH_ERROR" },
  { status: "PARSING_ERROR" },
  { status: 500, data: "" },
])("identifies simulator transport failures: %j", (error) => {
  expect(getApiErrorMessage(error, "route simulator")).toBe(
    "Failed to establish HTTP connection to route simulator",
  );
});

it("preserves descriptive simulator API errors", () => {
  expect(
    getApiErrorMessage(
      { status: 400, data: { error: { message: "Invalid dialed number" } } },
      "route simulator",
    ),
  ).toBe("Invalid dialed number");
});
