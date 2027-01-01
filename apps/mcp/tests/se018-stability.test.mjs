import assert from "node:assert/strict";
import fs from "node:fs/promises";
import path from "node:path";
import test from "node:test";
import { computeRecoveryBackoffMs } from "../dist/sessions.js";

test("SE-018: computeRecoveryBackoffMs applies bounded exponential backoff with [0.75x, 1.0x] jitter", () => {
  // Attempt 1: base = 500ms -> [375, 500]
  assert.equal(computeRecoveryBackoffMs(1, () => 0), 375);
  assert.equal(computeRecoveryBackoffMs(1, () => 1), 500);
  assert.equal(computeRecoveryBackoffMs(1, () => 0.5), 438);

  // Attempt 2: base = 1500ms -> [1125, 1500]
  assert.equal(computeRecoveryBackoffMs(2, () => 0), 1125);
  assert.equal(computeRecoveryBackoffMs(2, () => 1), 1500);

  // Attempt 3: base = 4500ms -> [3375, 4500]
  assert.equal(computeRecoveryBackoffMs(3, () => 0), 3375);
  assert.equal(computeRecoveryBackoffMs(3, () => 1), 4500);

  // Attempt 4+: base capped at 5000ms -> [3750, 5000]
  assert.equal(computeRecoveryBackoffMs(4, () => 0), 3750);
  assert.equal(computeRecoveryBackoffMs(4, () => 1), 5000);
  assert.equal(computeRecoveryBackoffMs(8, () => 0.4), 4250);
});

test("SE-018: viewer pauses pollTimer when hidden and Windows StopUnattendedHost bounds post-TerminateProcess wait", async () => {
  const viewerPath = path.resolve(import.meta.dirname, "../ui/viewer.ts");
  const viewerSource = await fs.readFile(viewerPath, "utf8");
  assert.match(viewerSource, /function stopPollTimer\(\)/);
  assert.match(viewerSource, /function startPollTimer\(\)/);
  assert.match(viewerSource, /document\.addEventListener\("visibilitychange"/);
  assert.doesNotMatch(viewerSource, /window\.setInterval\(\(\)\s*=>\s*\{\s*void poll\(\);\s*\},\s*1000\)/);

  const serviceHostPath = path.resolve(
    import.meta.dirname,
    "../../desktop/src/platform/windows/service/service_host.cpp",
  );
  const serviceHostSource = await fs.readFile(serviceHostPath, "utf8");
  assert.match(
    serviceHostSource,
    /TerminateProcess\(unattended_process_,\s*ERROR_PROCESS_ABORTED\);[\s\S]{0,240}WaitForSingleObject\(unattended_process_,\s*5000\)/,
  );
  assert.doesNotMatch(
    serviceHostSource,
    /TerminateProcess\(unattended_process_,\s*ERROR_PROCESS_ABORTED\);[\s\S]{0,240}WaitForSingleObject\(unattended_process_,\s*INFINITE\)/,
  );
});
