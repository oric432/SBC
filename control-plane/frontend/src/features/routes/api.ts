import { createApi, fetchBaseQuery } from "@reduxjs/toolkit/query/react";
import { unwrap } from "@/lib/api";
import type { RouteRule, RouteSnapshot, SwapRoutePayload } from "./types";

export const routesApi = createApi({
  reducerPath: "routesApi",
  baseQuery: fetchBaseQuery({ baseUrl: "/api/b2bua" }),
  tagTypes: ["Routes"],
  endpoints: (builder) => ({
    getRoutes: builder.query<RouteSnapshot, void>({
      query: () => "/routes",
      transformResponse: unwrap<RouteSnapshot>,
      providesTags: ["Routes"],
    }),
    createRoute: builder.mutation<RouteRule, RouteRule>({
      query: (body) => ({ url: "/routes", method: "POST", body }),
      transformResponse: unwrap<RouteRule>,
      invalidatesTags: ["Routes"],
    }),
    updateRoute: builder.mutation<RouteRule, RouteRule>({
      query: (body) => ({
        url: `/routes/${encodeURIComponent(body.id)}`,
        method: "PUT",
        body,
      }),
      transformResponse: unwrap<RouteRule>,
      invalidatesTags: ["Routes"],
    }),
    swapRoute: builder.mutation<RouteRule, SwapRoutePayload>({
      query: ({ id, ...body }) => ({
        url: `/routes/${encodeURIComponent(id)}/swap`,
        method: "PATCH",
        body,
      }),
      transformResponse: unwrap<RouteRule>,
      invalidatesTags: ["Routes"],
    }),
    deleteRoute: builder.mutation<void, string>({
      query: (id) => ({
        url: `/routes/${encodeURIComponent(id)}`,
        method: "DELETE",
      }),
      transformResponse: unwrap<void>,
      invalidatesTags: ["Routes"],
    }),
  }),
});

export const {
  useGetRoutesQuery,
  useCreateRouteMutation,
  useUpdateRouteMutation,
  useSwapRouteMutation,
  useDeleteRouteMutation,
} = routesApi;
