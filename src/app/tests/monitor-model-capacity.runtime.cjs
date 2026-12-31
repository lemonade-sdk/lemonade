/*
 * The Model Capacity card names every type the server reports in `max_models`.
 * A type without its own label silently reads "Model", so the server's list is
 * the source of truth here.
 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const root = path.resolve(__dirname, '..');
const repoRoot = path.resolve(root, '../..');
const read = (...parts) => fs.readFileSync(path.join(...parts), 'utf8').replace(/\r\n/g, '\n');

const router = read(repoRoot, 'src/cpp/server/router.cpp');
const limits = router.match(/json Router::get_max_model_limits\(\) const \{\n([\s\S]*?)\n\}/);
assert.ok(limits, 'router.cpp must define Router::get_max_model_limits()');
const types = [...limits[1].matchAll(/\{"([^"]+)",/g)].map(match => match[1]);
assert.ok(types.includes('llm'), 'no model types found in Router::get_max_model_limits()');

const monitor = read(root, 'src/components/Monitor.tsx');
const label = monitor.match(/\nfunction typeLabel\([\s\S]*?\n\}/);
assert.ok(label, 'Monitor.tsx must define typeLabel()');
const compiled = ts.transpileModule(`${label[0]}\nexports.typeLabel = typeLabel;`, {
  compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS },
});
const exported = {};
Function('exports', compiled.outputText)(exported);

const labels = types.map(type => exported.typeLabel(type, key => key));
const unnamed = types.filter((_, index) => labels[index] === 'Model');
assert.deepEqual(unnamed, [], `typeLabel() has no label for: ${unnamed.join(', ')}`);
assert.equal(new Set(labels).size, labels.length, `model types share a label: ${labels.join(', ')}`);

const cell = monitor.match(/<span className="dash2-cap__type">(.*?)<\/span>/);
assert.ok(cell, 'the Model Capacity card must render a type cell');
assert.equal(cell[1], '{typeLabel(type, t)}', 'the type cell must name each model type once');

console.log('Monitor model capacity labels: server types named once passed.');
