import { expect, test, type Page } from '@playwright/test';

const modelId = 'user.Qwen-Image-GGUF-Q4_K_M';
const checkpoint = 'unsloth/Qwen-Image-GGUF:qwen-image-Q4_K_M.gguf';

async function mockServer(page: Page, loadError: string): Promise<{ registrations: Record<string, unknown>[] }> {
  const registrations: Record<string, unknown>[] = [];
  const model = {
    id: modelId,
    name: modelId,
    checkpoint,
    recipe: 'sd-cpp',
    type: 'image',
    labels: ['custom', 'image'],
    source: 'huggingface',
    registry_source: 'huggingface',
    downloaded: true,
    suggested: true,
  };
  await page.route('**/api/v1/health**', route => route.fulfill({
    json: { status: 'ok', version: 'test', all_models_loaded: [] },
  }));
  await page.route('**/api/v1/system-info**', route => route.fulfill({
    json: { recipes: { 'sd-cpp': {
      default_backend: 'cpu', modality: 'Image', uses_ctx_size: false,
      backends: { cpu: { state: 'installed', version: 'test', tier: 'core' } },
      options: [],
      supported_modes: ['image', 'video'],
      required_checkpoints: ['main'],
      optional_checkpoints: ['text_encoder', 'vae', 't5xxl'],
    } } },
  }));
  await page.route('**/api/v1/models**', async route => {
    const pathname = new URL(route.request().url()).pathname;
    if (pathname === '/api/v1/models') return route.fulfill({ json: { data: [model] } });
    if (pathname.endsWith('/options')) return route.fulfill({ json: {
      model_name: modelId, recipe: 'sd-cpp', saved: {}, effective: {}, defaults: {},
      resolved_ctx_size: 0, load_command: '',
    } });
    if (pathname.endsWith('/files')) return route.fulfill({ json: { files: [] } });
    if (pathname === '/api/v1/models/register') {
      registrations.push(route.request().postDataJSON() as Record<string, unknown>);
      return route.fulfill({ json: { model_name: modelId } });
    }
    return route.fallback();
  });
  await page.route('**/api/v1/load', route => route.fulfill({
    status: 500,
    json: { error: {
      message: loadError, type: 'model_load_error', code: 'model_load_error', requested_model: modelId,
    } },
  }));
  return { registrations };
}

async function loadFromModels(page: Page): Promise<void> {
  await page.goto('/');
  await page.locator('.titlebar__nav').getByText('Models', { exact: true }).click();
  await page.locator(`.model-list-panel__list [data-model-id="${modelId}"]`).click();
  await page.getByRole('button', { name: `Load ${modelId}`, exact: true }).click();
}

test('an image model holding only the diffusion model opens its definition with what is missing', async ({ page }) => {
  const { registrations } = await mockServer(page,
    `Failed to load model '${modelId}': sd-server failed to start. The image checkpoint holds only the `
    + 'diffusion model; missing companion checkpoints: text_encoder, vae');
  await loadFromModels(page);

  const editor = page.locator('.custom-model-editor__title');
  await expect(editor).toHaveText('Edit custom model');
  await expect(page.locator('#custom-model-editor-error')).toContainText('needs a text encoder and a VAE');
  for (const role of ['text_encoder', 'vae']) {
    await expect(page.locator(`[data-checkpoint-role="${role}"] input`)).toHaveAttribute('aria-required', 'true');
    await expect(page.locator(`[data-checkpoint-role="${role}"] input`)).toHaveAttribute('aria-invalid', 'true');
  }

  await page.locator('[data-checkpoint-role="text_encoder"] input')
    .fill('unsloth/Qwen2.5-VL-7B-Instruct-GGUF:Qwen2.5-VL-7B-Instruct-UD-Q4_K_XL.gguf');
  await page.locator('[data-checkpoint-role="vae"] input')
    .fill('Comfy-Org/Qwen-Image_ComfyUI:split_files/vae/qwen_image_vae.safetensors');
  await page.getByRole('button', { name: 'Save', exact: true }).click();
  await expect.poll(() => registrations.length).toBe(1);
  expect(registrations[0]).toMatchObject({
    model_name: modelId,
    source: 'huggingface',
    checkpoints: {
      main: checkpoint,
      text_encoder: 'unsloth/Qwen2.5-VL-7B-Instruct-GGUF:Qwen2.5-VL-7B-Instruct-UD-Q4_K_XL.gguf',
      vae: 'Comfy-Org/Qwen-Image_ComfyUI:split_files/vae/qwen_image_vae.safetensors',
    },
  });
});

test('any other load failure stays an error on the model', async ({ page }) => {
  await mockServer(page, `Failed to load model '${modelId}': sd-server failed to start`);
  await loadFromModels(page);

  await expect(page.getByText('sd-server failed to start').first()).toBeVisible();
  await expect(page.locator('.custom-model-editor__title')).toHaveCount(0);
});
