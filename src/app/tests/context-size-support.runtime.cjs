const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const webpack = require('webpack');

async function bundleModelConfiguration() {
  const outputPath = fs.mkdtempSync(path.join(os.tmpdir(), 'lemonade-ctx-support-'));
  const config = {
    mode: 'development',
    target: 'node',
    entry: path.resolve(__dirname, '../src/modelConfiguration.ts'),
    output: { path: outputPath, filename: 'modelConfiguration.cjs', library: { type: 'commonjs2' } },
    resolve: { extensions: ['.ts', '.tsx', '.js'] },
    module: { rules: [{ test: /\.tsx?$/, use: 'ts-loader', exclude: /node_modules/ }] },
    optimization: { minimize: false },
  };
  await new Promise((resolve, reject) => {
    webpack(config, (error, stats) => {
      if (error) return reject(error);
      if (stats?.hasErrors()) return reject(new Error(stats.toString({ all: false, errors: true })));
      resolve();
    });
  });
  return { outputPath, modulePath: path.join(outputPath, 'modelConfiguration.cjs') };
}

const chatModel = recipe => ({ model_name: `m-${recipe}`, recipe, labels: ['chat'] });

(async () => {
  const { outputPath, modulePath } = await bundleModelConfiguration();
  try {
    const { modelSupportsContextSize } = require(modulePath);
    const systemInfo = {
      recipes: {
        llamacpp: { uses_ctx_size: true },
        loom: { uses_ctx_size: false },
        legacy: {},
      },
    };

    assert.equal(modelSupportsContextSize(chatModel('llamacpp'), systemInfo), true);
    // lemond answers 400 "Unknown option 'ctx_size'" for these, so the field must not be offered.
    assert.equal(modelSupportsContextSize(chatModel('loom'), systemInfo), false,
      'a recipe whose descriptor does not use ctx_size must not offer it');
    assert.equal(modelSupportsContextSize(chatModel('collection.router'), systemInfo), false,
      'a recipe /system-info does not list has no descriptor accepting ctx_size');

    // Without the metadata, keep offering it rather than hide it on every model.
    assert.equal(modelSupportsContextSize(chatModel('loom')), true);
    assert.equal(modelSupportsContextSize(chatModel('legacy'), systemInfo), true);

    assert.equal(modelSupportsContextSize({ model_name: 'e', recipe: 'llamacpp', labels: ['embeddings'] }, systemInfo), false);
    assert.equal(modelSupportsContextSize(null, systemInfo), false);

    console.log('context-size support follows recipe metadata');
  } finally {
    fs.rmSync(outputPath, { recursive: true, force: true });
  }
})().catch(error => {
  console.error(error);
  process.exit(1);
});
