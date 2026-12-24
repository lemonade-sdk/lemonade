const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const filename = path.resolve(__dirname, '../src/features/monitor/uptime.ts');
const compiled = ts.transpileModule(fs.readFileSync(filename, 'utf8'), {
  compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS },
  fileName: filename,
  reportDiagnostics: true,
});
assert.deepEqual(
  (compiled.diagnostics || []).filter(d => d.category === ts.DiagnosticCategory.Error),
  [],
  'monitor uptime helper must compile',
);

const exported = {};
Function('exports', 'require', compiled.outputText)(exported, require);
const { formatLastUsed, formatModelTimes, formatUptime, isEpochMs } = exported;

const now = Date.UTC(2026, 11, 21, 13, 6, 0);
assert.equal(formatUptime(now - 0, now), '0s uptime');
assert.equal(formatUptime(now - 59_000, now), '59s uptime');
assert.equal(formatUptime(now - 60_000, now), '1m uptime');
assert.equal(formatUptime(now - (4 * 3600 + 12 * 60) * 1000, now), '4h 12m uptime');
assert.equal(formatUptime(now - 256 * 3600 * 1000 - 5 * 60_000, now), '256h 5m uptime');
assert.equal(formatUptime(now + 60_000, now), '0s uptime');

assert.equal(formatLastUsed(now, now), 'just now');
assert.equal(formatLastUsed(now - 2_000, now), 'just now');
assert.equal(formatLastUsed(now - 12_000, now), '12s ago');
assert.equal(formatLastUsed(now - 5 * 60_000, now), '5m ago');
assert.equal(formatLastUsed(now - 3 * 3600_000, now), '3h ago');

const monitor = fs.readFileSync(path.resolve(__dirname, '../src/components/Monitor.tsx'), 'utf8');
assert.match(monitor, /formatModelTimes\(model, now\)/);

// Legacy servers report steady-clock milliseconds; they must be hidden, not
// rendered as decades-old epoch timestamps.
assert.equal(isEpochMs(501_728_587), false);
assert.equal(isEpochMs(Date.UTC(2020, 0, 1) - 1), false);
assert.equal(isEpochMs(Date.UTC(2026, 11, 21)), true);

assert.deepEqual(
  formatModelTimes({ loaded_at: 501_728_587, last_use: 501_728_587 }, now),
  { uptime: null, lastUsed: null },
);
assert.deepEqual(
  formatModelTimes({ loaded_at: now - 65_000, last_use: now - 12_000 }, now),
  { uptime: '1m uptime', lastUsed: 'used 12s ago' },
);
assert.deepEqual(
  formatModelTimes({ loaded_at: 0, last_use: now - 3 * 3600_000 }, now),
  { uptime: null, lastUsed: 'used 3h ago' },
);

console.log('Monitor uptime regression checks passed.');
