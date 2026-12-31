import { expect, test, type Locator, type Page } from '@playwright/test';
import { enableNexusMesh, resumedNexusMesh, setupNexusAccount } from './nexusAccountFixture';

for (const action of ['create', 'join'] as const) {
  test(`an unregistered device with a saved label can ${action} an account`, async ({ page }, testInfo) => {
    const fixture = await setupNexusAccount(page, { joined: false, registered: false, deviceKey: true });
    const previous = { id: 'previous-group', deviceName: 'Previous account' };
    await page.evaluate(value => localStorage.setItem('lemonade_nexus_account_labels', JSON.stringify({
      'http://127.0.0.1:13305': value,
    })), previous);
    await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
    const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
    await expect(dialog.getByRole('radio', { name: 'Create account' })).toBeChecked();
    await expect(dialog.getByRole('radio', { name: 'Use this device’s key' })).toHaveCount(0);
    await expect(dialog.getByRole('radio', { name: 'Join by invitation' })).toBeVisible();
    expect(await page.evaluate(() => JSON.parse(localStorage.getItem('lemonade_nexus_account_labels')!)[
      'http://127.0.0.1:13305'])).toEqual(previous);
    if (action === 'join') {
      await dialog.getByRole('radio', { name: 'Join by invitation' }).check();
      await dialog.getByRole('textbox', { name: 'Invitation code or token' }).fill('12345678');
    }
    await page.screenshot({ path: testInfo.outputPath('unregistered-setup.png') });
    await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
    await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
    expect(fixture.calls.find(call => call.path.endsWith('/key/unlock'))?.body).toEqual({ defer_join: action === 'join' });
    expect(fixture.calls.filter(call => call.path.endsWith('/join'))).toHaveLength(action === 'join' ? 1 : 0);
  });
}

test('a migrated user identity retains its registered passkey unlock', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { joined: false, registered: true });
  fixture.state.identity_source = 'user';
  fixture.state.unlock = 'passkey';
  await enableNexusMesh(page);
  expect(fixture.calls.some(call => call.path.endsWith('/passkey/unlock'))).toBe(true);
  expect(fixture.calls.some(call => call.path.endsWith('/key/unlock'))).toBe(false);
});

for (const registered of [false, true]) {
  test(`remote setup stays local-only for a ${registered ? 'registered' : 'new'} device`, async ({ page }) => {
    const fixture = await setupNexusAccount(page, { remote: true, deviceKey: true, joined: false, registered });
    await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
    const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
    await expect(dialog).toContainText('Set up this server through its local controller or SSH forwarding.');
    await expect(dialog).toContainText('http://192.168.10.20:13305');
    await expect(dialog.getByRole('button', { name: 'Enable Mesh', exact: true })).toHaveCount(0);
    await expect(dialog.getByRole('radio')).toHaveCount(0);
    await dialog.getByRole('button', { name: 'Check again', exact: true }).click();
    await expect(dialog).toContainText('After setup, manage it through the authenticated Nexus mesh.');
    expect(fixture.calls.some(call => call.method === 'POST' || call.path.includes('/passkey/'))).toBe(false);
    await expect(page.getByRole('button', { name: 'Mesh disabled', exact: true })).toBeVisible();
  });
}

test('Accounts content fills the pane without a page header', async ({ page }) => {
  await setupNexusAccount(page);
  const content = page.locator('.connect__layout');
  const pane = page.locator('.connect__main');
  const contentBounds = await content.boundingBox();
  const paneBounds = await pane.boundingBox();
  expect(contentBounds!.height).toBeGreaterThan(paneBounds!.height - 2);
  await expect(page.getByRole('button', { name: 'Enable Mesh', exact: true }).first()).toBeInViewport();
  await page.getByRole('button', { name: 'Mesh disabled', exact: true }).click();
  const menu = page.getByRole('dialog', { name: 'Lemonade Account', exact: true });
  await expect(menu.locator('.nexus-account-menu__header .nexus-account-summary')).toBeVisible();
  await expect(menu.locator('h2')).not.toBeInViewport();
});

const avatarFile = { name: 'profile.png', mimeType: 'image/png', buffer: Buffer.from(
  'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+a6XcAAAAASUVORK5CYII=', 'base64') };

test('disabling Mesh removes the network and management controls', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await expect(page.locator('.nexus-view-heading')).toHaveCount(0);
  await enableNexusMesh(page);
  await expect(page.locator('.nexus-view-heading')).toBeVisible();
  await page.getByRole('radio', { name: 'Advanced', exact: true }).check();
  await expect(page.locator('.nexus-hierarchy')).toBeVisible();
  await page.getByRole('button', { name: 'Disable Mesh', exact: true }).click();
  await expect(page.locator('.nexus-view-heading')).toHaveCount(0);
  await expect(page.locator('.nexus-hierarchy')).toHaveCount(0);
  expect(fixture.state.locked).toBe(true);
  expect(fixture.state.mesh_up).toBe(false);
  await expect(page.getByRole('button', { name: 'Enable Mesh', exact: true })).toBeVisible();
});

test('account images survive re-enabling Mesh and propagate removal', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  await page.getByLabel('Profile image file', { exact: true }).setInputFiles(avatarFile);
  await expect(page.locator('.nexus-account-trigger img')).toBeVisible();
  expect(fixture.avatar.revision).toBe(1);
  const saved = fixture.avatar.image;
  await page.getByRole('button', {name: 'Disable Mesh', exact: true}).click();
  await expect(page.locator('.nexus-account-trigger img')).toHaveCount(0);
  await enableNexusMesh(page);
  await expect(page.locator('.nexus-account-trigger img')).toHaveAttribute('src', saved!);
  fixture.avatar = {...fixture.avatar, image: null, revision: 2};
  await expect(page.locator('.nexus-account-trigger img')).toHaveCount(0, {timeout: 22000});
  await page.getByLabel('Profile image file', { exact: true }).setInputFiles(avatarFile);
  await expect(page.locator('.nexus-account-trigger img')).toBeVisible();
  await page.getByRole('button', {name: 'Remove image', exact: true}).click();
  await expect(page.locator('.nexus-account-trigger img')).toHaveCount(0);
  expect(fixture.avatar.image).toBeNull();
});

test('a failed image save preserves the current image', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  await page.getByLabel('Profile image file', {exact: true}).setInputFiles(avatarFile);
  await expect(page.locator('.nexus-account-trigger img')).toBeVisible();
  const saved = fixture.avatar.image;
  fixture.rejectWrites = true;
  await page.getByRole('button', {name: 'Remove image', exact: true}).click();
  await expect(page.getByRole('alert')).toContainText('The mesh could not save the image.');
  await expect(page.locator('.nexus-account-trigger img')).toHaveAttribute('src', saved!);
});

test('older meshes keep Enable Mesh working and hide the profile image controls', async ({ page }) => {
  await setupNexusAccount(page, {avatarUnsupported: true});
  await enableNexusMesh(page);
  await expect(page.locator('.nexus-page .nexus-account-summary .nexus-avatar')).toBeVisible();
  await expect(page.getByRole('button', {name: 'Change profile image', exact: true})).toHaveCount(0);
  await expect(page.locator('.nexus-account-summary').getByRole('status')).toHaveCount(0);
});

test('a device without write access sees the account image but no image controls', async ({ page }) => {
  await setupNexusAccount(page, {readOnly: true});
  await enableNexusMesh(page);
  await expect(page.locator('.nexus-page .nexus-account-summary .nexus-avatar')).toBeVisible();
  await expect(page.getByRole('button', {name: 'Change profile image', exact: true})).toHaveCount(0);
  await expect(page.locator('.nexus-account-summary').getByRole('status')).toHaveCount(0);
});

test('a late image-save response cannot restore a signed-out account', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  let release!: () => void;
  fixture.avatarSaveGate = new Promise<void>(resolve => { release = resolve; });
  const response = page.waitForResponse(reply => reply.url().endsWith('/nexus/account/avatar'));
  await page.getByLabel('Profile image file', {exact: true}).setInputFiles(avatarFile);
  await expect.poll(() => fixture.calls.some(call => call.path.endsWith('/account/avatar'))).toBe(true);
  await page.getByRole('button', {name: 'Disable Mesh', exact: true}).click();
  release();
  await response;
  await expect(page.getByRole('button', {name: 'Mesh disabled', exact: true})).toBeVisible();
  await expect(page.locator('.nexus-account-trigger img')).toHaveCount(0);
});

test('an unlocked mesh does not enable the account automatically', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await expect(page.getByRole('button', { name: 'Mesh disabled' })).toBeVisible();
  await expect(page.locator('.nexus-account-summary').getByText('Mesh disabled', { exact: true })).toBeVisible();
  await expect(page.locator('.nexus-devices')).toHaveCount(0);
  expect(fixture.calls.some(call => call.path.endsWith('/account') || call.path.endsWith('/enable'))).toBe(false);
});

test('the account dropdown opens Enable Mesh and restores focus when cancelled', async ({ page }) => {
  await setupNexusAccount(page);
  const trigger = page.getByRole('button', { name: 'Mesh disabled' });
  await trigger.click();
  const menu = page.getByRole('dialog', { name: 'Lemonade Account' });
  await menu.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog).toBeVisible();
  await expect(menu).toHaveCount(0);
  await dialog.getByRole('button', { name: 'Cancel', exact: true }).click();
  await expect(trigger).toBeFocused();
});

test('browser Enable Mesh moves a registered passkey device to its device key', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { desktop: false, joined: false });
  fixture.state.identity_source = 'system';
  fixture.state.unlock = 'passkey';
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog).toContainText('only the Lemonade desktop app can verify');
  await expect(dialog).not.toContainText('Open the Lemonade desktop app');
  await expect(dialog.getByRole('radio', { name: 'Use this device’s key' })).toBeChecked();
  expect(fixture.calls.some(call => call.method === 'POST')).toBe(false);
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  expect(fixture.calls.filter(call => call.path.endsWith('/key/unlock')).map(call => call.body)).toEqual([{ defer_join: false, replace_passkey: true }]);
  expect(fixture.calls.some(call => call.path.includes('/passkey/'))).toBe(false);
  expect(fixture.state.unlock).toBe('device_key');
});

test('a browser sets up a packaged server with its system identity key', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { desktop: false, joined: false, registered: false });
  fixture.state.identity_source = 'system';
  fixture.state.unlock = 'passkey';
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog).not.toContainText('desktop app');
  await expect(dialog.getByRole('radio', { name: 'Create account' })).toBeChecked();
  await expect(dialog.getByRole('radio', { name: 'Join by invitation' })).toBeVisible();
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  expect(fixture.calls.filter(call => call.path.endsWith('/key/unlock')).map(call => call.body)).toEqual([{ defer_join: false }]);
  expect(fixture.calls.some(call => call.path.includes('/passkey/'))).toBe(false);
});

test('a browser enables a device-key device without the desktop app', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { desktop: false, deviceKey: true, joined: false });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog).not.toContainText('desktop app');
  await expect(dialog.getByRole('radio', { name: 'Use this device’s key' })).toBeChecked();
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  expect(fixture.calls.filter(call => call.path.endsWith('/key/unlock')).map(call => call.body)).toEqual([{ defer_join: false }]);
  expect(fixture.calls.some(call => call.path.includes('/passkey/'))).toBe(false);
});

test('a browser on the local network manages a device-key server through its public port', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { localNetwork: true, desktop: false, deviceKey: true, joined: false });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog).not.toContainText('local controller or SSH forwarding');
  await expect(dialog.getByRole('radio', { name: 'Use this device’s key' })).toBeChecked();
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh: Remote server', exact: true })).toBeVisible();
  expect(fixture.calls.filter(call => call.path.endsWith('/key/unlock')).map(call => call.body)).toEqual([{ defer_join: false }]);
  expect(fixture.calls.some(call => call.path.includes('/passkey/'))).toBe(false);
  expect(fixture.calls.every(call => call.origin === 'http://192.168.10.20:13305')).toBe(true);
});

test('creating an account registers and verifies before showing its role', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { registered: false, joined: false });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog.getByRole('radio', { name: 'Create account' })).toBeChecked();
  await expect(dialog.getByRole('textbox', { name: 'Account name' })).toHaveCount(0);
  const submit = dialog.getByRole('button', { name: 'Enable Mesh', exact: true });
  const device = dialog.getByRole('textbox', { name: 'Device name', exact: true });
  await expect(device).toHaveValue('My laptop');
  await device.fill(''); await expect(submit).toBeDisabled();
  await device.fill('Studio PC');
  await submit.click();
  await expect(page.getByRole('button', { name: 'Mesh: Studio PC', exact: true })).toBeVisible();
  await expect(page.locator('.nexus-role')).toHaveText('Admin');
  const paths = fixture.calls.map(call => call.path);
  expect(fixture.calls.find(call => call.path.endsWith('/device'))?.body).toEqual({ device_name: 'Studio PC' });
  expect(paths.findIndex(path => path.endsWith('/passkey/register'))).toBeGreaterThan(-1);
  expect(paths.findIndex(path => path.endsWith('/account'))).toBeGreaterThan(paths.findIndex(path => path.endsWith('/passkey/unlock')));
});

test('a device waiting for its key from the tray shows no passkey form', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { needsUserKey: true, joined: false });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog.getByRole('status')).toHaveText('Waiting for your device key from the Lemonade tray.');
  await expect(dialog.getByRole('button', { name: 'Enable Mesh', exact: true })).toHaveCount(0);
  await expect(dialog.getByRole('textbox', { name: 'Device name', exact: true })).toHaveCount(0);
  expect(fixture.calls.some(call => call.path.endsWith('/enable') || call.path.includes('/passkey/'))).toBe(false);
  delete fixture.state.needs_user_key;
  await dialog.getByRole('button', { name: 'Check again', exact: true }).click();
  await expect(dialog.getByRole('textbox', { name: 'Device name', exact: true })).toHaveValue('My laptop');
});

test('an unnamed device is prefilled with its host name', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { registered: false, joined: false });
  fixture.state.device_name = '';
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog.getByRole('textbox', { name: 'Device name', exact: true })).toHaveValue('studio-mac');
  delete fixture.state.hostname;
  await dialog.getByRole('button', { name: 'Check again', exact: true }).click();
  await expect(dialog.getByRole('textbox', { name: 'Device name', exact: true })).toHaveValue('This computer');
});

test('a user identity whose keystore is unavailable shows the server\'s reason', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { needsUserKey: true, joined: false });
  fixture.state.identity_source = 'user';
  fixture.state.error = 'no usable OS keystore in this session';
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog.getByRole('alert')).toHaveText('no usable OS keystore in this session');
  await expect(dialog).not.toContainText('Lemonade tray');
  await expect(dialog.getByRole('button', { name: 'Enable Mesh', exact: true })).toHaveCount(0);
  expect(fixture.calls.some(call => call.path.endsWith('/enable') || call.path.includes('/passkey/'))).toBe(false);
});

test('a degraded server shows a reconnecting state instead of its error', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { deviceKey: true });
  fixture.state.status = 'degraded';
  fixture.state.error = 'No network server found for mesh.example.';
  fixture.state.error_retryable = true;
  await page.reload();
  await resumedNexusMesh(page);
  const panel = page.locator('.nexus-mesh');
  await expect(panel.getByRole('status').filter({ hasText: 'temporarily unavailable' })).toHaveText('The network is temporarily unavailable. Reconnecting…');
  await expect(panel).not.toContainText('No network server found');
  delete fixture.state.error_retryable;
  // The next status poll (every 5 s) carries the refusal.
  await expect(panel.getByRole('alert')).toContainText('No network server found for mesh.example.', { timeout: 15000 });
});

test('each device card lists once and only servers this device has a path to offer Run chat here', async ({ page }, testInfo) => {
  const fixture = await setupNexusAccount(page, { deviceKey: true });
  const server = { ...fixture.state.members[1], is_inference: true, can_connect: true };
  fixture.state.members.push({ ...server, node_id: 'gpu', device_name: 'GPU box', connection_type: 'p2p' },
    { ...server, node_id: 'cpu', device_name: 'Office PC', connection_type: 'unknown' },
    { ...server, node_id: 'away', device_name: 'Travel laptop', is_online: false });
  fixture.state.members[1].is_inference = false;
  await page.reload();
  await resumedNexusMesh(page);
  const names = ['My laptop', 'Kitchen PC', 'GPU box', 'Office PC', 'Travel laptop'];
  const checkPanel = async (panel: Locator) => {
    const cards = panel.locator('.nexus-devices li');
    await expect(cards).toHaveCount(names.length);
    for (const name of names) await expect(panel.getByText(name, { exact: true })).toHaveCount(1);
    await expect(cards.first()).toContainText('My laptop');
    await expect(cards.first().locator('.nexus-pill').filter({ hasText: 'This device' })).toHaveCount(1);
    await expect(panel.getByText('Chat runs on', { exact: true })).toHaveCount(0);
    const control = (name: string) => panel.getByRole('button', { name: `Run chat on ${name}`, exact: true });
    await expect(control('My laptop')).toHaveAttribute('aria-pressed', 'true');
    await expect(control('My laptop')).toHaveText('Chat runs here');
    await expect(control('GPU box')).toBeEnabled();
    await expect(control('GPU box')).toHaveText('Run chat here');
    await expect(control('Office PC')).toBeDisabled();
    await expect(cards.filter({ hasText: 'Office PC' }).locator('.nexus-pill--connection')).toHaveText('Connecting');
    await expect(control('Travel laptop')).toBeDisabled();
    await expect(cards.filter({ hasText: 'Travel laptop' }).locator('.nexus-pill--connection')).toHaveText('Offline');
    await expect(control('Kitchen PC')).toHaveCount(0);
    await expect(cards.filter({ hasText: 'Kitchen PC' }).locator('.nexus-pill').filter({ hasText: 'Client' })).toHaveCount(1);
  };
  await checkPanel(page.locator('.nexus-mesh'));
  await page.locator('.nexus-mesh').screenshot({ path: testInfo.outputPath('mesh-devices-run-chat-here.png') });
  await page.getByRole('button', { name: 'Mesh: My laptop', exact: true }).click();
  const menu = page.getByRole('dialog', { name: 'Lemonade Account', exact: true });
  await expect(menu.getByText('Chat runs on', { exact: true })).toHaveCount(0);
  await checkPanel(menu.locator('.nexus-device-disclosure'));
  await menu.screenshot({ path: testInfo.outputPath('account-menu-devices-run-chat-here.png') });
  await menu.getByRole('button', { name: 'Run chat on GPU box', exact: true }).click();
  await expect(menu.getByRole('button', { name: 'Run chat on GPU box', exact: true })).toHaveAttribute('aria-pressed', 'true');
  await expect(menu.getByRole('button', { name: 'Run chat on My laptop', exact: true })).toHaveAttribute('aria-pressed', 'false');
  await expect.poll(() => fixture.calls.some(call => call.path.includes('/nexus/peers/gpu/'))).toBe(true);
});

const passkeyCalls = (fixture: { calls: { path: string }[] }) => fixture.calls.filter(call => call.path.includes('/passkey/'));
const keyUnlocks = (fixture: { calls: { path: string; body: Record<string, unknown> | null }[] }) => fixture.calls.filter(call => call.path.endsWith('/key/unlock')).map(call => call.body);

test('a device-key device re-enables through key/unlock without a passkey', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { deviceKey: true, joined: false });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog.getByRole('radio', { name: 'Use this device’s key' })).toBeChecked();
  await expect(dialog).not.toContainText('passkey');
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  expect(keyUnlocks(fixture)).toEqual([{ defer_join: false }]);
  expect(passkeyCalls(fixture)).toEqual([]);
  expect(fixture.calls.some(call => call.path.endsWith('/join'))).toBe(false);
});

test('a device-key server whose mesh is up resumes the account on load', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { deviceKey: true });
  await resumedNexusMesh(page);
  expect(keyUnlocks(fixture)).toEqual([]);
  expect(passkeyCalls(fixture)).toEqual([]);
  expect(fixture.calls.some(call => call.path.endsWith('/device') || call.path.endsWith('/enable'))).toBe(false);
  expect(fixture.calls.some(call => call.path.endsWith('/account'))).toBe(true);
});

test('a device-key device creates the account with its key', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { deviceKey: true, joined: false, registered: false });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog.getByRole('radio', { name: 'Create account' })).toBeChecked();
  await expect(dialog).not.toContainText('passkey');
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  await expect(page.locator('.nexus-role')).toHaveText('Admin');
  expect(keyUnlocks(fixture)).toEqual([{ defer_join: false }]);
  expect(passkeyCalls(fixture)).toEqual([]);
  expect(fixture.calls.some(call => call.path.endsWith('/join'))).toBe(false);
});

test('a device-key device joins by invitation after a deferred key unlock', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { deviceKey: true, joined: false, registered: false, readOnly: true });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await dialog.getByRole('radio', { name: 'Join by invitation' }).check();
  await dialog.getByRole('textbox', { name: 'Invitation code or token' }).fill('12345678');
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  expect(keyUnlocks(fixture)).toEqual([{ defer_join: true }]);
  expect(passkeyCalls(fixture)).toEqual([]);
  const paths = fixture.calls.map(call => call.path);
  expect(paths.findIndex(path => path.endsWith('/join'))).toBeGreaterThan(paths.findIndex(path => path.endsWith('/key/unlock')));
  expect(fixture.calls.find(call => call.path.endsWith('/join'))?.body).toEqual({ code: '12345678' });
});

test('an unreachable network during key unlock is a retryable error', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { deviceKey: true, joined: false });
  fixture.unlockUnreachable = true;
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(dialog.getByRole('alert')).toContainText('No network server found for mesh.example. The network could not be reached. Try again shortly.');
  await expect(page.getByRole('button', { name: 'Mesh disabled' })).toBeVisible();
  expect(fixture.calls.some(call => call.path.endsWith('/account'))).toBe(false);
  fixture.unlockUnreachable = false;
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  expect(keyUnlocks(fixture)).toEqual([{ defer_join: false }, { defer_join: false }]);
  expect(passkeyCalls(fixture)).toEqual([]);
});

test('cancelled passkey verification keeps the draft and signed-out state', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { cancelPasskey: true });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await dialog.getByRole('textbox', { name: 'Device name', exact: true }).fill('Studio PC');
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(dialog.getByRole('alert')).toContainText('cancelled');
  await expect(dialog.getByRole('textbox', { name: 'Device name', exact: true })).toHaveValue('Studio PC');
  await expect(page.getByRole('button', { name: 'Mesh disabled' })).toBeVisible();
  expect(fixture.calls.some(call => call.path.endsWith('/account'))).toBe(false);
});

test('joining validates both invitation formats and keeps the member role', async ({ page }) => {
  const fixture = await setupNexusAccount(page, { registered: false, joined: false, readOnly: true });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await dialog.getByRole('radio', { name: 'Join by invitation' }).check();
  const invitation = dialog.getByRole('textbox', { name: 'Invitation code or token' });
  const submit = dialog.getByRole('button', { name: 'Enable Mesh', exact: true });
  await invitation.fill('1234567'); await expect(submit).toBeDisabled();
  await invitation.fill(`lnk_${'a'.repeat(64)}`); await expect(submit).toBeEnabled();
  await invitation.fill(`lnk_${'z'.repeat(64)}`); await expect(submit).toBeDisabled();
  await invitation.fill('12345678'); await submit.click();
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  await expect(page.locator('.nexus-role')).toHaveCount(0);
  expect(fixture.calls.find(call => call.path.endsWith('/join'))?.body).toEqual({ code: '12345678' });
});

test('disconnect clears account devices and locks the server', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  await expect(page.locator('.nexus-devices')).toContainText('Kitchen PC');
  await page.getByRole('button', { name: 'Disable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh disabled' })).toBeVisible();
  await expect(page.locator('.nexus-devices')).toHaveCount(0);
  expect(fixture.calls.some(call => /\/(lock|disable)$/.test(call.path))).toBe(true);
});

test('a reload keeps a passkey device signed out and stores no account state', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  const reads = fixture.calls.filter(call => call.path.endsWith('/account')).length;
  await page.reload();
  await expect(page.getByRole('button', { name: 'Mesh disabled' })).toBeVisible();
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog.getByRole('radio', { name: 'Use this device’s key' })).toBeChecked();
  await expect(dialog.getByRole('radio', { name: 'Create account' })).toHaveCount(0);
  await expect(dialog.getByRole('textbox', { name: 'Account name' })).toHaveCount(0);
  expect(fixture.calls.filter(call => call.path.endsWith('/account')).length).toBe(reads);
  expect(await page.evaluate(() => Object.keys(localStorage).filter(key => key.startsWith('lemonade_nexus_account')))).toEqual([]);
});

test('read-only members have no admin badge or invitation action', async ({ page }) => {
  await setupNexusAccount(page, { readOnly: true });
  await enableNexusMesh(page);
  await expect(page.locator('.nexus-role')).toHaveCount(0);
  await expect(page.getByRole('button', { name: 'Connect another device' })).toHaveCount(0);
});

async function createInvitation(page: Page) {
  await page.getByRole('button', { name: 'Connect another device' }).click();
  const dialog = page.getByRole('dialog', { name: 'Connect another device' });
  await expect(dialog.getByRole('textbox', { name: 'Device name', exact: true })).toHaveCount(0);
  await dialog.getByRole('button', { name: 'Create invitation', exact: true }).click();
  return dialog;
}
const clipboard = (page: Page) => page.evaluate(() => navigator.clipboard.readText());

test('an authorized account creates an expiring device invitation with a readable code', async ({ page, context }) => {
  await context.grantPermissions(['clipboard-read', 'clipboard-write']);
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  const dialog = await createInvitation(page);
  await expect(dialog.getByLabel('Invitation code', { exact: true })).toHaveText('1234 5678');
  await expect(dialog).not.toContainText('lnk_');
  await expect(dialog.getByRole('timer')).toContainText('Expires in');
  await expect(dialog).toContainText('Closing this dialog does not revoke it.');
  await dialog.getByRole('button', { name: 'Copy invitation code', exact: true }).click();
  expect(await clipboard(page)).toBe('1234 5678');
  await dialog.getByRole('button', { name: 'Copy full invite token', exact: true }).click();
  expect(await clipboard(page)).toBe(`lnk_${'a'.repeat(64)}`);
  expect(fixture.calls.find(call => call.path.endsWith('/invites'))?.body).toEqual({ ttl_sec: 600, role: 'user' });
});

test('an older server without invitation codes still shows the token', async ({ page, context }) => {
  await context.grantPermissions(['clipboard-read', 'clipboard-write']);
  await setupNexusAccount(page, { inviteWithoutCode: true });
  await enableNexusMesh(page);
  const dialog = await createInvitation(page);
  await expect(dialog.getByLabel('Invitation code or token', { exact: true })).toHaveText(`lnk_${'a'.repeat(64)}`);
  await expect(dialog.getByRole('button', { name: 'Copy full invite token', exact: true })).toHaveCount(0);
  await dialog.getByRole('button', { name: 'Copy invitation', exact: true }).click();
  expect(await clipboard(page)).toBe(`lnk_${'a'.repeat(64)}`);
});

test('Advanced navigates recursive groups and leaves have no group actions', async ({ page }) => {
  await setupNexusAccount(page);
  await enableNexusMesh(page);
  await page.getByRole('radio', { name: 'Advanced', exact: true }).check();
  const team = page.getByRole('treeitem', { name: 'Team', exact: true });
  await team.click(); await team.press('ArrowRight');
  const lab = page.getByRole('treeitem', { name: 'Lab', exact: true });
  await lab.click(); await lab.press('ArrowRight');
  await page.getByRole('treeitem', { name: 'Lab workstation', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Add group', exact: true })).toHaveCount(0);
  await expect(page.locator('.nexus-tree-breadcrumbs')).toContainText('Home');
  await expect(page.locator('.nexus-tree-breadcrumbs')).toContainText('Lab workstation');
});

test('Advanced creates and renames groups using the existing controller key', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  await page.getByRole('radio', { name: 'Advanced', exact: true }).check();
  await page.getByRole('button', { name: 'Add group', exact: true }).click();
  await page.getByRole('textbox', { name: 'Group name', exact: true }).fill('Design');
  await page.getByRole('button', { name: 'Create group', exact: true }).click();
  await page.getByRole('treeitem', { name: 'Design', exact: true }).click();
  await page.getByRole('button', { name: 'Rename', exact: true }).click();
  await page.getByRole('textbox', { name: 'Group name', exact: true }).fill('Design team');
  await page.getByRole('button', { name: 'Save changes', exact: true }).click();
  await expect(page.getByRole('treeitem', { name: 'Design team', exact: true })).toBeVisible();
  const writes = fixture.calls.filter(call => call.method === 'POST' && call.path.includes('/tree/'));
  expect(writes.map(call => call.body)).toEqual([{ name: 'Design' }, { name: 'Design team' }]);
  expect(writes.every(call => call.authorization === 'Bearer fixture-server-key')).toBe(true);
});

test('a rejected group write retains its draft without a phantom node', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  fixture.rejectWrites = true;
  await page.getByRole('radio', { name: 'Advanced', exact: true }).check();
  await page.getByRole('button', { name: 'Add group', exact: true }).click();
  await page.getByRole('textbox', { name: 'Group name', exact: true }).fill('Design');
  await page.getByRole('button', { name: 'Create group', exact: true }).click();
  await expect(page.locator('.nexus-group-editor').getByRole('alert')).toContainText('cannot be changed');
  await expect(page.getByRole('textbox', { name: 'Group name', exact: true })).toHaveValue('Design');
  await expect(page.getByRole('treeitem', { name: 'Design', exact: true })).toHaveCount(0);
});

test('read-only tree capabilities hide mutation controls', async ({ page }) => {
  await setupNexusAccount(page, { readOnly: true });
  await enableNexusMesh(page);
  await page.getByRole('radio', { name: 'Advanced', exact: true }).check();
  await expect(page.getByText('You have read-only access to this group.')).toBeVisible();
  for (const name of ['Add group', 'Rename', 'Permissions']) await expect(page.getByRole('button', { name, exact: true })).toHaveCount(0);
});

test('invalid tree data is recoverable', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  fixture.invalidTree = true;
  await page.getByRole('radio', { name: 'Advanced', exact: true }).check();
  await expect(page.locator('.nexus-hierarchy').getByRole('alert')).toContainText('invalid group data');
  fixture.invalidTree = false;
  await page.getByRole('button', { name: 'Retry', exact: true }).click();
  await expect(page.getByRole('treeitem', { name: 'Home', exact: true })).toBeVisible();
});

test('Basic and Advanced retain the same width and toggle position', async ({ page }) => {
  await page.setViewportSize({ width: 1920, height: 1080 });
  await setupNexusAccount(page);
  await enableNexusMesh(page);
  const toggle = page.getByRole('group', { name: 'Management mode', exact: true });
  const basic = await toggle.boundingBox();
  const width = await page.locator('.nexus-page').evaluate(el => el.getBoundingClientRect().width);
  await page.getByRole('radio', { name: 'Advanced', exact: true }).check();
  expect(await toggle.boundingBox()).toEqual(basic);
  expect(await page.locator('.nexus-page').evaluate(el => el.getBoundingClientRect().width)).toBe(width);
});

async function selectionStyle(page: Page) {
  return page.locator('.workspace-nav button.is-active').evaluate(el => {
    const row = getComputedStyle(el), icon = getComputedStyle(el.querySelector('.workspace-nav__icon')!);
    return [row.backgroundColor, row.borderColor, row.color, row.boxShadow, icon.backgroundColor, icon.color];
  });
}

test('Nexus uses the shared Settings selection colors in both themes', async ({ page }) => {
  await setupNexusAccount(page);
  await page.addStyleTag({ content: '.workspace-nav button, .workspace-nav__icon { transition: none !important; }' });
  for (const theme of ['dark', 'light']) {
    if (theme === 'light') {
      await page.locator('.nexus-account-trigger').click();
      await page.getByRole('button', { name: 'Toggle theme', exact: true }).click();
      await page.keyboard.press('Escape');
    }
    const nexus = await selectionStyle(page);
    await page.getByRole('button', { name: 'MCP gateway', exact: true }).click();
    expect(await selectionStyle(page)).toEqual(nexus);
    await page.getByRole('button', { name: 'Accounts', exact: true }).click();
  }
});

test('light theme fills the device pills instead of outlining them in the raw tone', async ({ page }, testInfo) => {
  await setupNexusAccount(page);
  await enableNexusMesh(page);
  await page.getByRole('button', { name: 'Toggle theme', exact: true }).click();
  await expect(page.locator('html')).toHaveAttribute('data-theme', 'light');
  await page.getByRole('button', { name: 'Mesh: My laptop', exact: true }).click();
  const menu = page.getByRole('dialog', { name: 'Lemonade Account', exact: true });
  const row = menu.locator('.nexus-devices li').filter({ hasText: 'My laptop' });
  await expect(row.locator('.nexus-pill--accent')).toHaveText(['This device', 'Admin']);
  const accent = await page.evaluate(() => getComputedStyle(document.documentElement).getPropertyValue('--accent').trim());
  for (const pill of await menu.locator('.nexus-pill').all()) expect(await pill.evaluate(el => getComputedStyle(el).backgroundColor)).not.toBe('rgba(0, 0, 0, 0)');
  for (const pill of await row.locator('.nexus-pill--accent').all()) expect(await pill.evaluate(el => getComputedStyle(el).color)).not.toBe(accent);
  await menu.screenshot({ path: testInfo.outputPath('nexus-pills-light.png') });
});

test('the Accounts page uses the shared Settings controls and tokens in both themes', async ({ page }, testInfo) => {
  await page.setViewportSize({ width: 1440, height: 1300 });
  const fixture = await setupNexusAccount(page, { apiKey: '', deviceKey: true });
  fixture.state.mapped_endpoint = '203.0.113.9:64295'; fixture.state.mapping_protocol = 'natpmp';
  await page.reload();
  await resumedNexusMesh(page);
  const mode = page.getByRole('radio', { name: 'Advanced', exact: true });
  expect(await mode.evaluate(el => getComputedStyle(el).opacity)).toBe('0');
  await mode.check();
  await expect(page.locator('.nexus-view-mode label.is-selected')).toHaveText('Advanced');
  const endpoint = page.locator('.nexus-mesh .nexus-mesh-row__endpoint');
  expect(await endpoint.evaluate(el => getComputedStyle(el).fontSize)).toBe(await endpoint.evaluate(el => getComputedStyle(el.parentElement!).fontSize));
  fixture.state.members.push({ node_id: 'tablet', device_name: 'Tablet', tunnel_ip: '10.8.0.4', management_pubkey: 'tablet-key',
    permissions: ['read'], permissions_known: true, is_admin: false, is_online: true, can_remove: true });
  await page.getByRole('treeitem', { name: 'Kitchen PC' }).click();
  const table = page.locator('.nexus-access-table');
  await expect(table.getByRole('checkbox', { name: 'Tablet can connect', exact: true })).toBeVisible();
  const label = (await page.locator('.nexus-device-role .form-field__label').boundingBox())!;
  const select = (await page.getByLabel('Role in this group', { exact: true }).boundingBox())!;
  expect(label.y + label.height).toBeLessThanOrEqual(select.y);
  for (const column of [1, 2]) {
    const head = (await table.locator('thead th').nth(column).boundingBox())!;
    const cell = (await table.locator('tbody td').nth(column).boundingBox())!;
    expect(Math.abs(head.x - cell.x)).toBeLessThan(1);
    expect(Math.abs(head.width - cell.width)).toBeLessThan(1);
  }
  for (const summary of ['.nexus-device-access > summary', '.nexus-tree-identifiers > summary']) {
    expect(await page.locator(summary).evaluate(el => getComputedStyle(el).listStyleType)).toBe('none');
  }
  const pressed = page.getByRole('button', { name: 'Run chat on My laptop', exact: true });
  await expect(pressed).toHaveAttribute('aria-pressed', 'true');
  for (const theme of ['dark', 'light'] as const) {
    if (theme === 'light') {
      await page.getByRole('button', { name: 'Toggle theme', exact: true }).click();
      await expect(page.locator('html')).toHaveAttribute('data-theme', 'light');
      const accent = await page.evaluate(() => getComputedStyle(document.documentElement).getPropertyValue('--accent').trim());
      expect(await pressed.evaluate(el => getComputedStyle(el).color)).not.toBe(accent);
      expect(await page.locator('.nexus-mesh .nexus-mesh-row.is-selected').evaluate(el => getComputedStyle(el).borderTopColor)).not.toBe(accent);
    }
    await page.locator('.nexus-mesh').screenshot({ path: testInfo.outputPath(`nexus-mesh-${theme}.png`) });
    await page.locator('.nexus-tree-detail').screenshot({ path: testInfo.outputPath(`nexus-device-detail-${theme}.png`) });
  }
});

test('a rejected server API key gives actionable Enable Mesh guidance', async ({ page }) => {
  await setupNexusAccount(page, { unauthorized: true });
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('dialog', { name: 'Enable Mesh' }).getByRole('alert')).toContainText('Settings > Server');
});

test('lost account access clears the signed-in identity', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  fixture.accountError = true;
  await expect(page.getByRole('button', { name: 'Mesh disabled' })).toBeVisible({ timeout: 22000 });
  await expect(page.getByText('Account access ended. Enable Mesh again to continue.')).toBeVisible();
});


test('rate limiting preserves the verified account and recovers without another sign-in', async ({ page }) => {
  test.setTimeout(65000);
  const fixture = await setupNexusAccount(page);
  await enableNexusMesh(page);
  fixture.accountUnavailable = true;
  await expect(page.getByText('The network is temporarily unavailable. Reconnecting…')).toBeVisible({ timeout: 25000 });
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  fixture.accountUnavailable = false;
  await expect(page.getByText('The network is temporarily unavailable. Reconnecting…')).toHaveCount(0, { timeout: 20000 });
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  expect(fixture.calls.filter(call => call.path.endsWith('/passkey/unlock'))).toHaveLength(1);
});

test('API authentication failure does not report an offline server or block local Nexus', async ({ page }) => {
  await setupNexusAccount(page, { apiUnauthorized: true });
  await expect(page.getByRole('complementary', { name: 'Connection settings', exact: true }).getByText('API authentication required', { exact: true })).toBeVisible();
  await expect(page.getByText('Server offline', { exact: true })).toHaveCount(0);
  await enableNexusMesh(page);
  await expect(page.getByText('Mesh enabled', { exact: true })).toBeVisible();
});

test('an offline image source shows waiting guidance without blocking account access', async ({ page }) => {
  const fixture = await setupNexusAccount(page);
  fixture.avatar = {...fixture.avatar, revision:1, pending:true};
  await enableNexusMesh(page);
  await expect(page.getByText('Connect a device with this profile image to download it.')).toBeVisible();
  await expect(page.getByRole('button', { name:'Change profile image', exact:true })).toBeEnabled();
  await expect(page.locator('.nexus-account-summary img')).toHaveCount(0);
  fixture.avatar.pending = false;
  await expect(page.getByText('Connect a device with this profile image to download it.')).toHaveCount(0, {timeout:22000});
});
