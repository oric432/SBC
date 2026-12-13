// Keep syntax and the UTF-8 byte limit aligned with the backend's destinationPatternSchema.
const patternGrammar = /^_(?=.)(?:[0-9XNZ]|\[(?:[0-9](?:-[0-9])?)+\])*\.?$/;
const encoder = new TextEncoder();

type DialPatternFeedback = { description: string } | { error: string };

export function describeDialPattern(value: string): DialPatternFeedback {
  if (!value) return { error: "Destination pattern is required" };
  if (encoder.encode(value).length > 256) {
    return { error: "Destination pattern must be at most 256 bytes" };
  }
  if (!value.startsWith("_")) {
    return { description: `Matches exactly “${value}”.` };
  }
  if (!patternGrammar.test(value)) {
    return {
      error:
        "After _, use digits, X, N, Z, digit sets like [2-5], or a final dot.",
    };
  }
  for (const [, first, last] of value.matchAll(/([0-9])-([0-9])/g)) {
    if (first > last) {
      return { error: "Digit ranges must run from lowest to highest." };
    }
  }

  const tokens = value.match(/[0-9XNZ]|\[[^\]]+\]/g) ?? [];
  const wildcard = value.endsWith(".");
  const prefix = value.slice(1).match(/^[0-9]*/)?.[0] ?? "";
  const remaining = tokens.slice(prefix.length);

  if (!remaining.length) {
    if (!wildcard) return { description: `Matches exactly “${prefix}”.` };
    return {
      description: prefix
        ? `Starts with ${prefix}, followed by one or more characters.`
        : "Any non-empty dial string.",
    };
  }

  if (!wildcard && remaining.every((token) => token === "X")) {
    return {
      description: prefix
        ? `${tokens.length}-digit numbers starting with ${prefix}.`
        : tokens.length === 1
          ? "Any single digit."
          : `Any ${tokens.length}-digit number.`,
    };
  }

  const digits = remaining.map((token) => {
    switch (token) {
      case "X":
        return "any digit";
      case "N":
        return "a digit from 2–9";
      case "Z":
        return "a digit from 1–9";
      default: {
        if (!token.startsWith("[")) return token;
        const choices = token.match(/[0-9](?:-[0-9])?/g) ?? [];
        return choices.map((choice) => choice.replace("-", "–")).join(" or ");
      }
    }
  });
  const sequence = [...(prefix ? [prefix] : []), ...digits];
  if (wildcard) sequence.push("one or more characters");
  return { description: `Matches ${sequence.join(", then ")}.` };
}
