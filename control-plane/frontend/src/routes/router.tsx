import { createBrowserRouter, Navigate } from "react-router-dom";

import { EngineDetailsPage } from "@/features/engine-status/EngineDetailsPage";
import { AppShell } from "@/components/layout/AppShell";
import { ActiveCallsPage } from "@/features/active-calls/ActiveCallsPage";
import { CallHistoryPage } from "@/features/call-history/CallHistoryPage";
import { RegistrationsPage } from "@/features/registrations/RegistrationsPage";
import { RoutesPage } from "@/features/routes/RoutesPage";
import { SipUsersPage } from "@/features/sip-users/SipUsersPage";

export const router = createBrowserRouter([
    {
        path: "/",
        element: <AppShell />,
        children: [
            { path: "engine-details", element: <EngineDetailsPage />, handle: { title: "Engine Details" } },
            { index: true, element: <Navigate to="/routes" replace /> },
            { path: "routes", element: <RoutesPage />, handle: { title: "Routes" } },
            { path: "active-calls", element: <ActiveCallsPage />, handle: { title: "Active Calls" } },
            { path: "call-history", element: <CallHistoryPage />, handle: { title: "Call History" } },
            { path: "sip-users", element: <SipUsersPage />, handle: { title: "SIP Users" } },
            { path: "registrations", element: <RegistrationsPage />, handle: { title: "Registrations" } },
        ],
    },
]);
