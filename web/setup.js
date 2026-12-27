'use strict';
const state = document.getElementById('state'), go = document.getElementById('go');

async function check() {
  if (window.isSecureContext && location.protocol === 'https:') {
    state.textContent = navigator.canShare ? 'This is the secure version, so the Share button is on. You can add it to your home screen now.' : "This is the secure version, but this browser doesn't support sharing files.";
    return;
  }
  let port = 0;
  try { port = (await (await fetch('/api/library')).json()).httpsPort; }
  catch { state.textContent = "Can't reach your PS5."; return; }
  if (!port) {
    state.textContent = "Your PS5 couldn't start its secure version, so only downloads are available.";
    document.getElementById('cert').hidden = true;
    return;
  }
  const url = `https://${location.hostname}:${port}`;
  try {
    await fetch(url + '/api/ping', { mode: 'no-cors', cache: 'no-store' }); // fails unless trusted
    state.textContent = 'This phone trusts your PS5.';
    go.href = url;
    go.hidden = false;
  } catch {
    state.textContent = "This phone doesn't trust your PS5's certificate yet.";
  }
}
check();
document.addEventListener('visibilitychange', () => { if (!document.hidden) check(); });
