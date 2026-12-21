import { expect, test, type Page } from '@playwright/test';

const model = 'Qwen3.8-27B-GGUF';
const tinyPng = Buffer.from(
  'iVBORw0KGgoAAAANSUhEUgAAAAQAAAAECAIAAAAmkwkpAAAAFElEQVR4nGPUCNjCAANMDEgANwcAOxABNO6ch9MAAAAASUVORK5CYII=',
  'base64',
);

const event = (delta: Record<string, unknown>, finishReason: string | null = null) =>
  `data: ${JSON.stringify({ id: 'mock-vision', choices: [{ index: 0, delta, finish_reason: finishReason }] })}\n\n`;
const complete = (delta: Record<string, unknown>, finishReason = 'stop') =>
  event(delta) + event({}, finishReason) + 'data: [DONE]\n\n';

async function mockVisionModel(page: Page, toolsEnabled = false) {
  if (!toolsEnabled) {
    await page.addInitScript(() => localStorage.setItem('lemonade:mcp_enabled', 'false'));
  }
  await page.route(/\/api\/v1\/health(?:\?.*)?$/, route => route.fulfill({
    json: {
      status: 'ok', version: 'test', model_loaded: model,
      all_models_loaded: [{
        model_name: model, type: 'llm', recipe: 'llamacpp', device: 'vulkan',
        input_modalities: ['text', 'image'], output_modalities: ['text'],
      }],
    },
  }));
  await page.route(/\/api\/v1\/models(?:\?.*)?$/, route => route.fulfill({
    json: { data: [{
      id: model, name: model, type: 'llm', recipe: 'llamacpp',
      labels: ['chat', 'vision', 'tool-calling'],
      input_modalities: ['text', 'image'], output_modalities: ['text'],
    }] },
  }));
}

async function sendImage(page: Page) {
  await page.goto('/');
  await expect(page.locator('.composer__input')).toHaveAttribute('placeholder', /Message Qwen3\.8-27B-GGUF/);
  await page.locator('.composer input[type="file"]').setInputFiles({
    name: 'tiny.png', mimeType: 'image/png', buffer: tinyPng,
  });
  await expect(page.locator('.composer__image-thumb')).toHaveCount(1);
  await page.locator('.composer__input').fill('what do you see');
  await page.locator('.composer__send').click();
}

async function reloadConnected(page: Page) {
  await Promise.all([
    page.waitForResponse(response => response.url().includes('/api/v1/health') && response.ok()),
    page.reload(),
  ]);
}
async function followUp(page: Page) {
  const input = page.locator('.composer__input');
  await expect(input).toHaveAttribute('placeholder', /Message Qwen3/);
  await input.fill('Follow up');
  const response = page.waitForResponse(/\/api\/v1\/chat\/completions$/);
  await page.locator('.composer__send').click();
  return (await response).request().postDataJSON().messages as Array<{ role: string; content: unknown }>;
}

test('vision length termination is reported as an error, not a blank reply', async ({ page }) => {
  await mockVisionModel(page);
  let requests = 0;
  await page.route(/\/api\/v1\/chat\/completions$/, async route => {
    requests++;
    await route.fulfill({
      status: 200, contentType: 'text/event-stream',
      body: complete({ reasoning_content: 'Analyzing the image...' }, 'length'),
    });
  });

  await sendImage(page);
  await expect(page.locator('.message--assistant').last()).toContainText('finish_reason=length');
  expect(requests).toBe(1);
});

test('reasoning-only completions cannot silently succeed without a finish reason', async ({ page }) => {
  await mockVisionModel(page);
  await page.route(/\/api\/v1\/chat\/completions$/, route => route.fulfill({
    status: 200, contentType: 'text/event-stream',
    body: event({ reasoning_content: '...' }) + 'data: [DONE]\n\n',
  }));

  await sendImage(page);
  await expect(page.locator('.message--assistant').last()).toContainText('no visible answer');
});

test('a reasoning-only stop preserves the reasoning and warning after reload', async ({ page }) => {
  await mockVisionModel(page, true);
  await page.route(/\/api\/v1\/chat\/completions$/, route => route.fulfill({
    contentType: 'text/event-stream',
    body: event({ reasoning_content: 'First reasoning chunk. ' })
      + complete({ reasoning_content: 'Second reasoning chunk.' }),
  }));

  await sendImage(page);
  const reply = page.locator('.message--assistant').last();
  await expect(reply.getByRole('alert')).toContainText('no visible answer');
  await expect(reply.locator('.message__thinking')).toContainText('First reasoning chunk. Second reasoning chunk.');
  await reloadConnected(page);
  await expect(reply.getByRole('alert')).toContainText('no visible answer');
  await expect(reply.locator('.message__thinking')).toContainText('First reasoning chunk. Second reasoning chunk.');
  await expect(reply.getByRole('button', { name: 'Branch conversation' })).toBeEnabled();
  const history = await followUp(page);
  expect(JSON.stringify(history)).not.toContain('First reasoning chunk.');
  expect(history).toContainEqual({ role: 'assistant', content: '' });
});

test('an empty stop still produces an error without a reasoning panel', async ({ page }) => {
  await mockVisionModel(page);
  await page.route(/\/api\/v1\/chat\/completions$/, route => route.fulfill({
    contentType: 'text/event-stream',
    body: complete({}),
  }));

  await sendImage(page);
  const reply = page.locator('.message--assistant.message--error').last();
  await expect(reply).toContainText('no visible answer');
  await expect(reply.locator('.message__thinking')).toHaveCount(0);
});

test('normal vision completions still work without a retry', async ({ page }) => {
  await mockVisionModel(page);
  await page.route(/\/api\/v1\/chat\/completions$/, route => route.fulfill({
    status: 200, contentType: 'text/event-stream',
    body: complete({ content: 'A screen beside a building.' }),
  }));

  await sendImage(page);
  await expect(page.locator('.message--assistant').last()).toContainText('A screen beside a building.');
});

test('an explicit DONE without a trailing newline still completes successfully', async ({ page }) => {
  await mockVisionModel(page);
  await page.route(/\/api\/v1\/chat\/completions$/, route => route.fulfill({
    status: 200, contentType: 'text/event-stream',
    body: event({ content: 'A complete answer.' }) + 'data: [DONE]',
  }));

  await sendImage(page);
  await expect(page.locator('.message--assistant').last()).toContainText('A complete answer.');
  await expect(page.locator('.message--error')).toHaveCount(0);
});

test('a stream without DONE is reported as an incomplete response', async ({ page }) => {
  await mockVisionModel(page);
  await page.route(/\/api\/v1\/chat\/completions$/, route => route.fulfill({
    status: 200, contentType: 'text/event-stream',
    body: event({ content: 'An unfinished reply.' }),
  }));

  await sendImage(page);
  await expect(page.locator('.message--assistant').last()).toContainText('ended before [DONE]');
});

test('a length-terminated partial answer and warning survive reload', async ({ page }) => {
  await mockVisionModel(page, true);
  let requests = 0;
  await page.route(/\/api\/v1\/chat\/completions$/, route => {
    requests++;
    return route.fulfill({
      status: 200, contentType: 'text/event-stream',
      body: complete({ content: 'Partial text', reasoning_content: 'Partial reasoning' }, 'length'),
    });
  });

  await sendImage(page);
  const reply = page.locator('.message--assistant').last();
  for (const reload of [false, true]) {
    if (reload) await reloadConnected(page);
    await expect(reply.getByRole('alert')).toContainText('finish_reason=length');
    await expect(reply).toContainText('Partial text');
    await expect(reply.locator('.message__thinking')).toContainText('Partial reasoning');
  }
  expect(requests).toBe(1);
  await expect(reply.getByRole('button', { name: 'Branch conversation' })).toBeEnabled();
  const history = await followUp(page);
  expect(history).toContainEqual({ role: 'assistant', content: 'Partial text' });
  expect(JSON.stringify(history)).not.toContain('Partial reasoning');
});

test('tool-heavy vision chat retries once without tools and keeps the image', async ({ page }) => {
  await mockVisionModel(page, true);
  const requests: Record<string, any>[] = [];
  await page.route(/\/api\/v1\/chat\/completions$/, async route => {
    const body = route.request().postDataJSON() as Record<string, any>;
    requests.push(body);
    await route.fulfill({
      status: 200, contentType: 'text/event-stream',
      body: body.tools
        ? complete({}, 'length')
        : complete({ content: 'A display in front of a building.' }),
    });
  });

  await sendImage(page);
  await expect(page.locator('.message--assistant').last()).toContainText('A display in front of a building.');
  expect(requests).toHaveLength(2);
  expect(requests[0].tools.length).toBeGreaterThan(0);
  expect(requests[1].tools).toBeUndefined();
  expect(requests[1].messages).toHaveLength(1);
  expect(requests[1].messages[0]).toEqual(requests[0].messages.at(-1));
  expect(requests[1].messages[0].content.some((part: { type: string }) => part.type === 'image_url')).toBe(true);
  await expect(page.locator('.message--assistant')).toHaveCount(1);
});

test('a second empty exhausted response is a hard error without another retry', async ({ page }) => {
  await mockVisionModel(page, true);
  const requests: Record<string, unknown>[] = [];
  await page.route(/\/api\/v1\/chat\/completions$/, async route => {
    requests.push(route.request().postDataJSON());
    await route.fulfill({
      status: 200, contentType: 'text/event-stream',
      body: complete({}, 'length'),
    });
  });

  await sendImage(page);
  await expect(page.locator('.message--assistant').last()).toContainText('finish_reason=length');
  expect(requests).toHaveLength(2);
  expect(requests[0]).toHaveProperty('tools');
  expect(requests[1]).not.toHaveProperty('tools');
});

test('a successful reply with tools enabled is not retried', async ({ page }) => {
  await mockVisionModel(page, true);
  const requests: Record<string, unknown>[] = [];
  await page.route(/\/api\/v1\/chat\/completions$/, async route => {
    requests.push(route.request().postDataJSON());
    await route.fulfill({
      status: 200, contentType: 'text/event-stream',
      body: complete({ content: 'Direct response with tools enabled.' }),
    });
  });

  await sendImage(page);
  await expect(page.locator('.message--assistant').last()).toContainText('Direct response with tools enabled.');
  expect(requests).toHaveLength(1);
  expect(requests[0]).toHaveProperty('tools');
});

test('a tools-enabled text completion reports exhaustion without a hidden retry', async ({ page }) => {
  await mockVisionModel(page, true);
  let requests = 0;
  await page.route(/\/api\/v1\/chat\/completions$/, route => {
    requests++;
    return route.fulfill({
      status: 200, contentType: 'text/event-stream',
      body: complete({ reasoning_content: 'No answer...' }, 'length'),
    });
  });

  await page.goto('/');
  await expect(page.locator('.composer__input')).toHaveAttribute('placeholder', /Message Qwen3\.8-27B-GGUF/);
  await page.locator('.composer__input').fill('Summarize this sentence.');
  await page.locator('.composer__send').click();
  await expect(page.locator('.message--assistant').last()).toContainText('finish_reason=length');
  expect(requests).toBe(1);
});

test('a completed tool result survives an empty length-limited follow-up', async ({ page }) => {
  await mockVisionModel(page, true);
  let requests = 0;
  const call = { index: 0, id: 'health-check', type: 'function', function: { name: 'get_server_health', arguments: '{}' } };
  await page.route(/\/api\/v1\/chat\/completions$/, async route => {
    requests++;
    const messages = route.request().postDataJSON().messages;
    if (requests === 2) {
      expect(messages).toContainEqual(expect.objectContaining({ role: 'tool', tool_call_id: call.id }));
    }
    await route.fulfill({
      contentType: 'text/event-stream',
      body: requests === 1 ? complete({ tool_calls: [call] }, 'tool_calls')
        : requests === 2 ? complete({}, 'length') : complete({ content: 'Follow-up answer' }),
    });
  });
  await sendImage(page);
  const reply = page.locator('.message--assistant').last();
  for (const reload of [false, true]) {
    if (reload) await reloadConnected(page);
    await expect(reply.getByRole('alert')).toContainText('finish_reason=length');
    await expect(reply).toContainText('Server: ok (test)');
    await expect(reply.getByRole('button', { name: 'Branch conversation' })).toBeEnabled();
  }
  expect(requests).toBe(2);
  const history = await followUp(page);
  expect(history).toContainEqual({ role: 'assistant', content: expect.stringContaining('Server: ok (test)') });
  expect(history.map(message => message.role)).not.toContain('tool');
  expect(requests).toBe(3);
});

test('an unfinished tool call alone is a hard error', async ({ page }) => {
  await mockVisionModel(page, true);
  await page.route(/\/api\/v1\/chat\/completions$/, route => route.fulfill({
    contentType: 'text/event-stream',
    body: complete({ tool_calls: [{ index: 0, id: 'unfinished', type: 'function',
      function: { name: 'get_server_health', arguments: '{' } }] }, 'length'),
  }));
  await page.goto('/');
  await expect(page.locator('.composer__input')).toHaveAttribute('placeholder', /Message Qwen3/);
  await page.locator('.composer__input').fill('Check health');
  await page.locator('.composer__send').click();
  const reply = page.locator('.message--assistant.message--error').last();
  await expect(reply).toContainText('finish_reason=length');
  await expect(reply.getByRole('button', { name: 'Branch conversation' })).toHaveCount(0);
  const history = await followUp(page);
  expect(history.map(message => message.role)).not.toContain('assistant');
  expect(history.map(message => message.role)).not.toContain('tool');
});
