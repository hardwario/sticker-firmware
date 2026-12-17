// Builds the LNS payload formatters (TTS / ChirpStack) with terser and checks
// their size against the CI cap (TTS formatter limit ~40 kB).
"use strict";
const { execFileSync } = require("child_process");
const fs = require("fs");

const CAP = 38000;
const ENTRY = ["decodeUplink", "encodeDownlink", "decodeDownlink"];
const BUILDS = [["decoder.js", "decoder.tts.js"], ["decoder-v1.js", "decoder-v1.tts.js"]];

let over = false;
for (const [src, out] of BUILDS) {
  execFileSync("npx", ["--yes", "terser@5.46.1", src, "--toplevel",
    "-c", `passes=2,top_retain=${JSON.stringify(ENTRY)}`,
    "-m", `reserved=${JSON.stringify(ENTRY.concat(["Decode", "Encode", "module"]))}`,
    "-o", out], { stdio: "inherit" });
  const n = fs.statSync(out).size;
  console.log(`${out}: ${n} B, headroom ${CAP - n} B of ${CAP}`);
  if (n > CAP) { console.error(`${out}: over the ${CAP} B cap`); over = true; }
}
process.exit(over ? 1 : 0);
