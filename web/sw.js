/* Lets the installed app open while the PS5 is off, showing the last list and
 * the thumbnails already seen. Captures themselves are never stored. */
'use strict';
const SHELL = 'shell-__BUILD__', DATA = 'data', THUMBS = 'thumbs', MAX_THUMBS = 1500;
const FILES = ['/', '/app.css', '/app.js', '/setup', '/setup.js', '/settings', '/settings.js', '/app.webmanifest', '/icon-192.png', '/icon-180.png'];

addEventListener('install', e => {
  skipWaiting();
  e.waitUntil(caches.open(SHELL).then(c => c.addAll(FILES)));
});
addEventListener('activate', e => e.waitUntil((async () => {
  for (const k of await caches.keys()) if (k.startsWith('shell-') && k !== SHELL) await caches.delete(k);
  await clients.claim();
})()));

/* The network, unless it fails or takes too long: a switched off console
 * doesn't refuse connections, it just never answers. */
async function fresh(request, cacheName, key, wait) {
  const cache = await caches.open(cacheName);
  const stop = new AbortController(), timer = setTimeout(() => stop.abort(), wait);
  try {
    const r = await fetch(request, { signal: stop.signal });
    if (r.ok) await cache.put(key, r.clone());
    return r;
  } catch (e) {
    const old = await cache.match(key);
    if (!old) throw e;
    const h = new Headers(old.headers);
    h.set('X-Offline', '1');
    return new Response(old.body, { status: 200, headers: h });
  } finally { clearTimeout(timer); }
}

async function thumb(request) {
  const cache = await caches.open(THUMBS), hit = await cache.match(request);
  if (hit) return hit;
  const r = await fetch(request);
  if (r.ok) {
    await cache.put(request, r.clone());
    if (Math.random() < 0.02) {
      const keys = await cache.keys();
      for (const k of keys.slice(0, Math.max(0, keys.length - MAX_THUMBS))) await cache.delete(k);
    }
  }
  return r;
}

addEventListener('fetch', e => {
  const u = new URL(e.request.url);
  if (e.request.method !== 'GET' || u.origin !== location.origin) return;
  if (u.pathname === '/api/library') e.respondWith(fresh(e.request, DATA, '/api/library', 15000));
  else if (u.pathname.startsWith('/api/thumb/')) e.respondWith(thumb(e.request));
  else if (FILES.includes(u.pathname)) e.respondWith(fresh(e.request, SHELL, u.pathname, 3000));
});
