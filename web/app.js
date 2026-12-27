'use strict';
const $ = id => document.getElementById(id);
const canShare = window.isSecureContext && !!navigator.share && !!navigator.canShare;
const standalone = matchMedia('(display-mode:standalone)').matches || navigator.standalone;
const store = {
  get: k => { try { return localStorage.getItem(k); } catch { return null; } },
  set: (k, v) => { try { localStorage.setItem(k, v); } catch { /* private browsing */ } },
};
const PAGE = 60;

let items = [], shown = [], drawn = 0, lastDay = '';
let kind = '', picking = false, picked = new Set();
let current = null;           // item open in the viewer
let ready = new Map();        // item key -> File, for sharing without a wait
const jobs = new Map();       // item key -> {state, progress, error}

const size = n => n >= 1e9 ? (n / 1e9).toFixed(1) + ' GB' : n >= 1e6 ? (n / 1e6).toFixed(n < 1e7 ? 1 : 0) + ' MB' : Math.max(1, Math.round(n / 1e3)) + ' KB';
const gameOf = it => it.title || it.titleId || 'Other captures';
const isWebm = it => it.ext === 'webm';
const thumb = it => `/api/thumb/${it.id}?v=${it.mtime}`;
const el = (tag, props, ...kids) => { const e = Object.assign(document.createElement(tag), props); e.append(...kids); return e; };

async function api(url, method = 'GET') {
  let r;
  try { r = await fetch(url, { method, headers: { 'X-Gallery': '1' } }); }
  catch { throw new Error("Can't reach your PS5. Check that it's on and the payload is running."); }
  const data = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(data.error || 'Your PS5 returned an error.');
  return Object.assign(data, { offline: r.headers.get('X-Offline') === '1' });
}

/* ---- library ---- */

function notice(text) { $('notice').textContent = text; $('notice').hidden = !text; }

async function load(force) {
  $('refresh').disabled = true;
  try {
    const lib = await api('/api/library' + (force ? '?refresh=1' : ''));
    items = lib.items;
    notice(lib.offline ? "Can't reach your PS5, so this is the list from last time. Load the payload and refresh." : '');
    fillGames();
    apply();
  } catch (e) {
    notice(e.message);
    if (!items.length) $('grid').replaceChildren();
  }
  $('refresh').disabled = false;
}

function fillGames() {
  const count = new Map(), was = $('game').value || store.get('game') || '';
  for (const it of items) count.set(gameOf(it), (count.get(gameOf(it)) || 0) + 1);
  const names = [...count.keys()].sort((a, b) => a.localeCompare(b));
  $('game').replaceChildren(new Option('All games', ''), ...names.map(n => new Option(`${n} (${count.get(n)})`, n)));
  $('game').value = count.has(was) ? was : '';
}

const orders = {
  new: (a, b) => b.taken - a.taken,
  old: (a, b) => a.taken - b.taken,
  big: (a, b) => b.size - a.size,
  small: (a, b) => a.size - b.size,
  game: (a, b) => gameOf(a).localeCompare(gameOf(b)) || b.taken - a.taken,
};

function apply() {
  const game = $('game').value, days = +$('when').value;
  const start = new Date();
  start.setHours(0, 0, 0, 0);
  start.setDate(start.getDate() - (days - 1));
  const since = days ? start / 1000 : 0;
  shown = items.filter(it => (!kind || it.kind === kind) && (!game || gameOf(it) === game) && it.taken >= since)
    .sort(orders[$('sort').value]);
  $('grid').replaceChildren();
  drawn = 0;
  lastDay = '';
  if (!shown.length) {
    const [head, text] = items.length
      ? ['Nothing matches', 'Try another game, type or date.']
      : ['No captures yet', 'Press the Create button on your controller to take a screenshot or save a clip, then refresh.'];
    $('grid').append(el('div', { className: 'empty' }, el('strong', { textContent: head }), text));
  }
  drawMore();
  const bytes = shown.reduce((n, it) => n + it.size, 0);
  $('count').textContent = shown.length ? `${shown.length} ${shown.length === 1 ? 'capture' : 'captures'}, ${size(bytes)}.` : '';
}

function heading(it) {
  const sort = $('sort').value;
  if (sort === 'game') return gameOf(it);
  if (sort !== 'new' && sort !== 'old') return '';
  const d = new Date(it.taken * 1000), today = new Date();
  const ago = Math.round((new Date().setHours(0, 0, 0, 0) - new Date(d).setHours(0, 0, 0, 0)) / 864e5);
  if (ago === 0) return 'Today';
  if (ago === 1) return 'Yesterday';
  return d.toLocaleDateString(undefined, { weekday: 'long', day: 'numeric', month: 'long', year: d.getFullYear() === today.getFullYear() ? undefined : 'numeric' });
}

const PLAY = '<svg viewBox="0 0 9 10" aria-hidden="true"><path d="M0 0l9 5-9 5z"/></svg>';

function tile(it) {
  const img = el('img', { src: thumb(it), alt: '', loading: 'lazy', decoding: 'async' });
  img.onerror = () => img.classList.add('bad');
  const what = it.kind === 'video' ? 'Recording' : 'Screenshot';
  const b = el('button', { className: 'tile' }, img, el('i'));
  b.setAttribute('aria-label', `${what}, ${gameOf(it)}, ${new Date(it.taken * 1000).toLocaleString()}`);
  b.dataset.id = it.id;
  if (it.kind === 'video' || it.ext === 'jxr') {
    const tag = el('b');
    if (it.kind === 'video') tag.innerHTML = PLAY;
    tag.append(it.kind === 'video' ? it.ext === 'webm' ? 'WebM' : 'MP4' : 'HDR');
    b.append(tag);
  }
  if (picking) b.setAttribute('aria-pressed', picked.has(it.id));
  return b;
}

function drawMore() {
  const out = [];
  for (const it of shown.slice(drawn, drawn + PAGE)) {
    const day = heading(it);
    if (day && day !== lastDay) out.push(el('h2', { textContent: day }));
    lastDay = day;
    out.push(tile(it));
  }
  drawn += PAGE;
  $('grid').append(...out);
}
new IntersectionObserver(e => { if (e[0].isIntersecting && drawn < shown.length) { drawMore(); fillScreen(); } }, { rootMargin: '1200px' }).observe($('more'));
/* The observer only fires on changes, so a tall screen may need another page. */
function fillScreen() {
  requestAnimationFrame(() => { if (drawn < shown.length && $('more').getBoundingClientRect().top < innerHeight + 1200) { drawMore(); fillScreen(); } });
}

$('grid').onclick = e => {
  const t = e.target.closest('.tile');
  if (!t) return;
  if (picking) {
    picked.has(t.dataset.id) ? picked.delete(t.dataset.id) : picked.add(t.dataset.id);
    t.setAttribute('aria-pressed', picked.has(t.dataset.id));
    drawBar();
  } else {
    history.pushState({ viewer: true }, '');
    open(shown.find(it => it.id === t.dataset.id));
  }
};
for (const b of document.querySelectorAll('[data-kind]')) b.onclick = () => {
  kind = b.dataset.kind;
  for (const o of document.querySelectorAll('[data-kind]')) o.setAttribute('aria-pressed', o === b);
  apply();
};
for (const id of ['game', 'when', 'sort']) $(id).onchange = () => { store.set(id, $(id).value); apply(); };
$('refresh').onclick = () => load(true);

/* ---- conversion ---- */

const choice = () => { const [mode, height] = $('quality').value.split('-'); return `mode=${mode}&height=${height}`; };
const keyOf = it => isWebm(it) ? it.id + $('quality').value : it.id;

/* Follows one conversion until it ends. */
async function follow(it, method) {
  const key = keyOf(it), url = `/api/convert/${it.id}?${choice()}`;
  if (jobs.get(key)?.polling) return;
  let job = { state: 'checking', polling: true }, misses = 0;
  jobs.set(key, job);
  for (;;) {
    try {
      Object.assign(job, { error: '' }, await api(url, method));
      misses = 0;
    } catch (e) {
      if (method === 'POST' || ++misses > 5) Object.assign(job, { state: 'failed', error: e.message });
    }
    method = 'GET';
    if (current?.id === it.id) drawActions();
    if (picking) drawBar();
    if (job.state !== 'queued' && job.state !== 'running' && !(job.state === 'checking' && misses)) break;
    await new Promise(r => setTimeout(r, 1000));
  }
  job.polling = false;
}

/* ---- getting files ---- */

function source(it) {
  if (it.kind === 'photo') return it.ext === 'jxr' ? `/api/jpeg/${it.id}?v=${it.mtime}` : `/api/file/${it.id}?`;
  return isWebm(it) ? `/api/mp4/${it.id}?${choice()}` : `/api/file/${it.id}?`;
}
const typeOf = it => it.kind === 'video' ? ['video/mp4', 'mp4'] : it.ext === 'png' ? ['image/png', 'png'] : ['image/jpeg', 'jpg'];

async function getFile(it, onProgress) {
  const key = keyOf(it);
  if (ready.has(key)) return ready.get(key);
  let r;
  try { r = await fetch(source(it)); } catch { throw new Error("Can't reach your PS5."); }
  if (!r.ok) throw new Error("Your PS5 couldn't send this capture.");
  const total = +r.headers.get('Content-Length'), parts = [], reader = r.body.getReader();
  let blob = new Blob([]), got = 0, waiting = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    parts.push(value);
    got += value.length;
    waiting += value.length;
    onProgress?.(total ? got / total : 0);
    /* Folding into a blob now and then lets the browser keep it on disk. */
    if (waiting > 32e6) { blob = new Blob([blob, ...parts.splice(0)]); waiting = 0; }
  }
  if (total && got !== total) throw new Error('The connection to your PS5 dropped. Try again.');
  const [type, ext] = typeOf(it), d = new Date(it.taken * 1000);
  const pad = n => String(n).padStart(2, '0');
  const stamp = `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}.${pad(d.getMinutes())}.${pad(d.getSeconds())}`;
  const name = gameOf(it).replace(/["\\/:*?<>|%\u0000-\u001f]/g, '');
  const file = new File([blob, ...parts], `${name} ${stamp}.${ext}`, { type });
  ready.set(key, file);
  return file;
}

/* True once the share sheet has been dealt with, false if it needs a new tap. */
async function shareFiles(files) {
  if (!navigator.canShare({ files })) throw new Error("This phone can't share these files together. Try fewer, or use Download.");
  try { await navigator.share({ files }); }
  catch (e) {
    if (e.name === 'NotAllowedError') return false; // the tap was too long ago
    if (e.name !== 'AbortError') throw new Error("Sharing didn't work. Try Download instead.");
  }
  return true;
}

function download(url) {
  const a = el('a', { href: url, download: '' });
  document.body.append(a);
  a.click();
  a.remove();
}

/* ---- viewer ---- */

let fetching = '', fetched = 0, problem = '';

function open(it) {
  current = it;
  problem = '';
  fetching = '';
  ready = new Map();
  const stage = $('stage');
  stage.querySelector('video')?.pause();
  if (it.kind === 'photo') {
    const small = el('img', { src: thumb(it), alt: '' });
    const full = el('img', { src: source(it), alt: `Screenshot from ${gameOf(it)}` });
    full.onload = () => small.remove();
    full.onerror = () => { full.remove(); stage.append(el('p', { textContent: "This screenshot couldn't be read." })); };
    stage.replaceChildren(small, full);
  } else {
    drawVideo(it);
  }
  $('title').textContent = gameOf(it);
  $('meta').textContent = `${new Date(it.taken * 1000).toLocaleString(undefined, { dateStyle: 'medium', timeStyle: 'short' })}, ${it.ext === 'jxr' ? 'HDR' : it.ext === 'webm' ? 'WebM' : it.ext.toUpperCase()}, ${size(it.size)}`;
  if (!$('viewer').open) $('viewer').showModal();
  drawActions();
  if (isWebm(it)) follow(it);
  else if (canShare && it.kind === 'photo') getFile(it).catch(() => {}); // so the first tap can share at once
}

function drawVideo(it, mp4) {
  const v = el('video', { src: mp4 ? source(it) : `/api/file/${it.id}`, poster: thumb(it), controls: true, playsInline: true, preload: 'metadata' });
  v.dataset.mp4 = mp4 ? keyOf(it) : '';
  v.onerror = () => {
    if (current !== it || $('stage').querySelector('p')) return;
    $('stage').append(el('p', { textContent: isWebm(it) && !mp4 ? "This phone can't play WebM. Convert it to MP4 to watch it here." : "This recording can't be played here. You can still download it." }));
  };
  $('stage').replaceChildren(v);
}

function drawActions() {
  const it = current, webm = isWebm(it), job = webm ? jobs.get(keyOf(it)) : { state: 'done' };
  const state = job?.state || 'none', busy = state === 'queued' || state === 'running', done = state === 'done';
  $('quality-row').hidden = !webm || busy;
  $('convert').hidden = !webm || busy || done || state === 'checking';
  $('cancel').hidden = !busy;
  $('job').hidden = !busy && !fetching;
  if (busy) {
    if (state === 'running') $('job-bar').value = job.progress; else $('job-bar').removeAttribute('value');
    $('job-text').textContent = state === 'running' ? `Converting ${Math.round(job.progress * 100)}%` : job.ahead ? `${job.ahead} ahead in the queue` : 'Starting';
  } else if (fetching) {
    $('job-bar').value = fetched;
    $('job-text').textContent = `Getting it ready ${Math.round(fetched * 100)}%`;
  }
  $('share').hidden = !canShare || !done;
  $('share').disabled = !!fetching;
  $('share').textContent = it.kind === 'video' && ready.has(keyOf(it)) ? 'Share now' : 'Share';
  $('save').hidden = !done;
  $('save').className = canShare ? 'button' : 'button main';
  $('save').textContent = webm ? 'Download MP4' : 'Download';
  $('save').href = source(it) + '&dl=1';
  $('original').hidden = !webm && it.ext !== 'jxr';
  $('original').textContent = webm ? 'Original WebM' : 'Original HDR file';
  $('original').href = `/api/file/${it.id}?dl=1`;
  $('want-share').hidden = canShare || window.isSecureContext;
  const text = problem || (state === 'failed' ? job.error : '');
  $('problem').textContent = text;
  $('problem').hidden = !text;
  /* Swap in the MP4 if the WebM wouldn't play here. */
  if (webm && done && $('stage').querySelector('p') && $('stage').querySelector('video')?.dataset.mp4 !== keyOf(it)) drawVideo(it, true);
}

$('quality').value = store.get('quality') || 'h264-0';
if (!$('quality').value) $('quality').value = 'h264-0';
$('quality').onchange = () => { store.set('quality', $('quality').value); problem = ''; follow(current); drawActions(); };
$('convert').onclick = () => { problem = ''; follow(current, 'POST'); };
$('cancel').onclick = () => api(`/api/convert/${current.id}?${choice()}`, 'DELETE').catch(e => { problem = e.message; drawActions(); });
$('share').onclick = async () => {
  const it = current, key = keyOf(it);
  problem = '';
  try {
    if (!ready.has(key)) {
      fetching = key;
      fetched = 0;
      drawActions();
      await getFile(it, p => { if (fetching === key) { fetched = p; drawActions(); } });
    }
    if (current === it) { fetching = ''; drawActions(); await shareFiles([ready.get(key)]); }
  } catch (e) { if (current === it) problem = e.message; }
  if (current === it) { fetching = ''; drawActions(); }
};

function step(by) {
  const next = shown[shown.indexOf(current) + by];
  if (next) open(next);
}
$('prev').onclick = () => step(-1);
$('next').onclick = () => step(1);
$('close').onclick = () => history.back();
$('viewer').oncancel = e => { e.preventDefault(); history.back(); };
addEventListener('popstate', () => {
  if (!$('viewer').open) return;
  $('viewer').close();
  $('stage').replaceChildren(); // stops playback and frees the connection
  current = null;
  fetching = '';
  ready = new Map();
});
addEventListener('keydown', e => {
  if (!current || e.target.matches('video,select')) return;
  if (e.key === 'ArrowLeft') step(-1);
  if (e.key === 'ArrowRight') step(1);
});
let touch = null;
$('stage').addEventListener('touchstart', e => {
  /* Leave pinches and the video's own seek bar alone. */
  const onBar = e.target.tagName === 'VIDEO' && e.touches[0].clientY > e.target.getBoundingClientRect().bottom - 90;
  touch = e.touches.length === 1 && !onBar && (window.visualViewport?.scale || 1) < 1.05 ? e.touches[0] : null;
}, { passive: true });
$('stage').addEventListener('touchend', e => {
  if (!touch || e.touches.length) return;
  const dx = e.changedTouches[0].clientX - touch.clientX, dy = e.changedTouches[0].clientY - touch.clientY;
  touch = null;
  if (Math.abs(dx) > 60 && Math.abs(dx) > 2 * Math.abs(dy)) step(dx < 0 ? 1 : -1);
  else if (dy > 110 && dy > 2 * Math.abs(dx)) history.back();
});

/* ---- selecting several ---- */

let sending = '';

const chosen = () => items.filter(it => picked.has(it.id));
const usable = it => !isWebm(it) || jobs.get(keyOf(it))?.state === 'done';

function drawBar(text) {
  const all = chosen(), webm = all.filter(it => !usable(it));
  const active = webm.filter(it => ['queued', 'running'].includes(jobs.get(keyOf(it))?.state));
  const failed = webm.filter(it => jobs.get(keyOf(it))?.state === 'failed');
  $('bar').hidden = !picking;
  $('bar-convert').hidden = !webm.length || active.length === webm.length;
  $('bar-convert').textContent = `Convert ${webm.length - active.length} to MP4`;
  $('bar-send').disabled = !all.length || !!sending || active.length > 0;
  $('bar-send').textContent = canShare && all.length && all.every(it => ready.has(keyOf(it))) ? 'Share now' : canShare ? 'Share' : 'Download';
  $('bar-text').textContent = text || sending || (active.length ? `Converting, ${active.length} to go` : failed.length ? `${failed.length} couldn't be converted. ${jobs.get(keyOf(failed[0])).error}` : all.length ? `${all.length} selected, ${size(all.reduce((n, it) => n + it.size, 0))}` : 'Tap captures to select them');
}
function pick(on) {
  picking = on;
  picked = new Set();
  ready = new Map();
  document.body.classList.toggle('picking', on);
  $('select').textContent = on ? 'Done' : 'Select';
  $('select').setAttribute('aria-pressed', on);
  for (const t of document.querySelectorAll('.tile')) on ? t.setAttribute('aria-pressed', false) : t.removeAttribute('aria-pressed');
  drawBar();
}
$('select').onclick = () => pick(!picking);
$('bar-convert').onclick = () => { for (const it of chosen()) if (!usable(it)) follow(it, 'POST'); };
$('bar-send').onclick = async () => {
  const all = chosen();
  let result = '';
  try {
    if (canShare) {
      if (all.some(it => !usable(it))) throw new Error('Convert the WebM recordings first.');
      for (const [i, it] of all.entries()) {
        sending = `Getting ${i + 1} of ${all.length} ready`;
        drawBar();
        await getFile(it);
      }
      sending = '';
      drawBar();
      if (!await shareFiles(all.map(it => ready.get(keyOf(it))))) result = 'Ready. Tap Share now.';
    } else {
      for (const [i, it] of all.entries()) {
        sending = `Downloading ${i + 1} of ${all.length}`;
        drawBar();
        download(usable(it) ? source(it) + '&dl=1' : `/api/file/${it.id}?dl=1`);
        await new Promise(r => setTimeout(r, 1200)); // browsers drop downloads started together
      }
    }
  } catch (e) { result = e.message; }
  sending = '';
  if (picking) drawBar(result);
};

/* ---- start ---- */

for (const id of ['when', 'sort']) if (store.get(id)) { $(id).value = store.get(id); if ($(id).selectedIndex < 0) $(id).selectedIndex = 0; }
if (!standalone && matchMedia('(hover:none)').matches && !store.get('tip')) {
  $('tip-text').textContent = 'Add this to your home screen to open it like an app.';
  $('tip').hidden = false;
}
$('tip-close').onclick = () => { store.set('tip', '1'); $('tip').hidden = true; };
document.addEventListener('visibilitychange', () => { if (!document.hidden && !current && !picking) load(); });
if (window.isSecureContext && 'serviceWorker' in navigator) navigator.serviceWorker.register('/sw.js').catch(() => {});
if (history.state?.viewer) history.replaceState(null, '');
load();
