// Drives the web app in Chrome at phone size: node tests/ui.js <http port> <screenshot dir>
// Needs the PC build running on that port with the generated captures, and playwright.
'use strict';
const assert = require('assert');
const { chromium } = require('playwright');

const port = +process.argv[2], dir = process.argv[3];

(async () => {
  const browser = await chromium.launch({ executablePath: process.env.CHROME || '/usr/bin/google-chrome', args: ['--no-sandbox'] });
  const context = await browser.newContext({ viewport: { width: 390, height: 780 }, hasTouch: true, isMobile: true, ignoreHTTPSErrors: true });
  const errors = [];
  context.on('page', p => p.on('pageerror', e => errors.push(String(e))));
  const shot = (p, name) => p.screenshot({ path: `${dir}/${name}.png` });
  const tiles = p => p.$$eval('.tile', t => t.length);

  // Plain HTTP: browse, filter, convert, download.
  const p = await context.newPage();
  await p.goto(`http://127.0.0.1:${port}/`);
  await p.waitForSelector('.tile');
  await p.waitForTimeout(1200);
  await shot(p, '1-grid');
  assert.equal(await tiles(p), 8);
  assert.equal(await p.evaluate(() => document.documentElement.scrollWidth), 390);
  await p.click('[data-kind=video]');
  assert.equal(await tiles(p), 4);
  await p.selectOption('#sort', 'big');
  await p.click('.tile');
  await p.selectOption('#quality', 'h264-720');
  await p.waitForTimeout(700);
  await shot(p, '2-clip');
  assert(await p.isHidden('#share'));
  await p.click('#convert');
  await p.waitForSelector('#job:not([hidden])');
  await shot(p, '3-converting');
  await p.waitForSelector('#save:not([hidden])', { timeout: 60000 });
  const [file] = await Promise.all([p.waitForEvent('download'), p.click('#save')]);
  assert.match(file.suggestedFilename(), /^ASTRO's PLAYROOM 2026-.*\.mp4$/);
  const before = await p.textContent('#meta');
  await p.focus('#close');
  await p.keyboard.press('ArrowRight');
  assert.notEqual(await p.textContent('#meta'), before);
  await p.click('#close');
  await p.waitForFunction(() => !document.getElementById('viewer').open);
  await p.click('[data-kind=""]');
  await p.click('#select');
  for (const t of (await p.$$('.tile')).slice(0, 4)) await t.click();
  await shot(p, '4-select');
  await p.goto(`http://127.0.0.1:${port}/setup`);
  await p.waitForTimeout(800);
  await shot(p, '5-setup');
  await p.setViewportSize({ width: 320, height: 640 });
  await p.goto(`http://127.0.0.1:${port}/`);
  await p.waitForSelector('.tile');
  assert.equal(await p.evaluate(() => document.documentElement.scrollWidth), 320);
  await shot(p, '9-narrow');
  await p.setViewportSize({ width: 390, height: 780 });
  await p.click('#settings');
  await p.waitForSelector('#keep:not([disabled])');
  assert.equal(await p.inputValue('#keep'), '24');
  assert.equal(await p.inputValue('#max'), '5');
  await p.selectOption('#keep', '72');
  await p.waitForFunction(() => document.getElementById('state').textContent.startsWith('Saved'));
  await p.reload();
  await p.waitForSelector('#keep:not([disabled])');
  assert.equal(await p.inputValue('#keep'), '72');
  await shot(p, '8-settings');

  // HTTPS: the share sheet, replaced by a stub that keeps the browser's tap rule.
  const s = await context.newPage();
  await s.addInitScript(() => {
    window.shared = [];
    navigator.canShare = () => true;
    navigator.share = async d => {
      if (!navigator.userActivation.isActive) throw new DOMException('', 'NotAllowedError');
      window.shared.push(d.files.map(f => ({ name: f.name, type: f.type, size: f.size })));
    };
  });
  const last = async n => { await s.waitForFunction(n => window.shared.length === n, n); return s.evaluate(() => window.shared.at(-1)); };
  await s.goto(`https://127.0.0.1:${port + 1}/`);
  await s.click('[data-kind=photo]');
  await s.click('.tile');
  await s.waitForTimeout(1200);
  await s.click('#share');
  assert.match((await last(1))[0].type, /^image\/(png|jpeg)$/);
  await shot(s, '6-share');
  await s.click('#close');
  await s.click('[data-kind=video]');
  await s.selectOption('#sort', 'big');
  await s.click('.tile');
  await s.selectOption('#quality', 'h264-720');
  await s.click('#share');
  const clip = (await last(2))[0];
  assert.equal(clip.type, 'video/mp4');
  assert(clip.size > 100000);
  await s.click('#close');
  await s.click('[data-kind=photo]');
  await s.click('#select');
  for (const t of (await s.$$('.tile')).slice(0, 3)) await t.click();
  await s.click('#bar-send');
  assert.equal((await last(3)).length, 3);

  const w = await browser.newPage({ viewport: { width: 1200, height: 760 }, colorScheme: 'dark' });
  await w.goto(`http://127.0.0.1:${port}/`);
  await w.waitForTimeout(1000);
  await shot(w, '7-desktop');

  assert.deepEqual(errors, []);
  await browser.close();
  console.log('ui ok');
})().catch(e => { console.error(e); process.exit(1); });
