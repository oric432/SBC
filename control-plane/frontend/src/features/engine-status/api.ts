import { createApi, fetchBaseQuery } from "@reduxjs/toolkit/query/react";
import { unwrap, type ApiResponse } from "@/lib/api";
import type { EngineConnectivity } from "./types";

export const ENGINE_STATUS_POLL_INTERVAL_MS = 5000;

export const engineStatusApi = createApi({
    reducerPath: "engineStatusApi",
    baseQuery: fetchBaseQuery({ baseUrl: "/api/engine", timeout: 10000 }),
    endpoints: (builder) => ({
        getEngineStatus: builder.query<EngineConnectivity, void>({
            query: () => "/status",
            transformResponse: (response: ApiResponse<EngineConnectivity>) => unwrap(response),
        }),
    }),
});

export const { useGetEngineStatusQuery } = engineStatusApi;
