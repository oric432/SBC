import { z } from "zod";

// The REST API accepts nonnegative signed 32-bit integers; zero is unlimited.
export const MAX_CALLS = 2147483647;

export const maxCallsField = z
  .string()
  .refine(
    (value) =>
      value === "" || (/^\d+$/.test(value) && Number(value) <= MAX_CALLS),
    `Enter a whole number from 0 to ${MAX_CALLS}`,
  );
