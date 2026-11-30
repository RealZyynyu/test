import { chromium } from 'playwright';
import { spawn } from 'node:child_process';
import { mkdir } from 'node:fs/promises';

const server = spawn('python3', ['-m', 'http.server', '4173', '--directory', 'ui/desktop'], { stdio: 'ignore' });
const browser = await chromium.launch({ headless: true });
const page = await browser.newPage({ viewport: { width: 1440, height: 900 }, deviceScaleFactor: 1 });
const errors = [];
page.on('pageerror', error => errors.push(error.message));

async function waitForServer() {
  let lastError;
  for (let attempt = 0; attempt < 50; attempt++) {
    if (server.exitCode !== null) throw new Error('Local web server exited with code ' + server.exitCode);
    try {
      const response = await fetch('http://127.0.0.1:4173/');
      if (response.ok) return;
      lastError = new Error('Local web server returned HTTP ' + response.status);
    } catch (error) {
      lastError = error;
    }
    await new Promise(resolve => setTimeout(resolve, 200));
  }
  throw new Error('Local web server did not become ready: ' + lastError?.message);
}

try {
  await waitForServer();
  await page.goto('http://127.0.0.1:4173/', { waitUntil: 'networkidle' });
  await mkdir('artifacts/vulpes-ui', { recursive: true });
  await page.screenshot({ path: 'artifacts/vulpes-ui/01-welcome.png' });
  const apps = ['finder', 'notes', 'arcade', 'settings', 'about', 'terminal'];
  for (const [index, app] of apps.entries()) {
    await page.locator('[data-open="' + app + '"]').first().click();
    await page.locator('[data-app="' + app + '"]').waitFor({ state: 'visible' });
    await page.screenshot({ path: 'artifacts/vulpes-ui/0' + (index + 2) + '-' + app + '.png' });
  }
  await page.locator('[data-open="settings"]').first().click();
  await page.locator('[data-app="settings"]').waitFor({ state: 'visible' });
  await page.locator('[data-theme-choice="dark"]').click();
  if (await page.locator('html').getAttribute('data-theme') !== 'dark') throw new Error('Dark theme did not activate');
  await page.screenshot({ path: 'artifacts/vulpes-ui/08-settings-dark.png' });
  await page.locator('[data-theme-choice="light"]').click();
  if (await page.locator('html').getAttribute('data-theme') !== 'light') throw new Error('Light theme did not activate');
  await page.locator('[data-open="terminal"]').first().click();
  await page.locator('[data-app="terminal"]').waitFor({ state: 'visible' });
  await page.locator('#terminal-input').fill('help');
  await page.locator('#terminal-input').press('Enter');
  if (!(await page.locator('#terminal-content').innerText()).includes('Preview commands: help')) throw new Error('Terminal help command failed');
  await page.locator('[data-open="finder"]').first().click();
  await page.locator('[data-folder="Applications"]').click();
  if (!(await page.locator('#file-grid').innerText()).includes('Terminal')) throw new Error('Finder Applications listing failed');
  if (errors.length) throw new Error('Browser errors: ' + errors.join('; '));
  console.log('PASS: desktop load, six app launches, eight screenshots, light/dark toggle, Terminal help, Finder Applications listing; no page errors.');
} finally {
  await browser.close();
  server.kill();
}
