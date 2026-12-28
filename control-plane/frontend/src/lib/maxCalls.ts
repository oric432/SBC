import { z } from "zod";

// The REST API accepts nonnegative signed 32-bit integers; zero is unlimited.
export const maxCallsField = z
  .string()
  .refine(
    (value) =>
      value === "" || (/^\d+$/.test(value) && Number(value) <= 2147483647),
    "Enter a whole number from 0 to 2147483647",
  );
