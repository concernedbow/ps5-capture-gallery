'use strict';
const keep = document.getElementById('keep'), max = document.getElementById('max'), state = document.getElementById('state');
const hours = h => h === 0 ? 'Never' : h % 24 === 0 && h > 24 ? `${h / 24} days` : h === 1 ? '1 hour' : `${h} hours`;

function fill(select, values, current, label) {
  /* A value set another way still has to show up. */
  if (!values.includes(current)) values = [...values, current].sort((a, b) => (a || Infinity) - (b || Infinity));
  select.replaceChildren(...values.map(v => new Option(label(v), v, false, v === current)));
}

async function sync(save) {
  keep.disabled = max.disabled = true;
  const query = save ? `?keepHours=${keep.value}&maxGb=${max.value}` : '';
  let r, s;
  try {
    r = await fetch('/api/settings' + query, { method: save ? 'POST' : 'GET', headers: { 'X-Gallery': '1' } });
    s = await r.json();
  } catch {
    state.textContent = "Can't reach your PS5, so the settings can't be changed right now.";
    return;
  }
  if (!r.ok) {
    await sync();
    state.textContent = s.error;
    return;
  }
  fill(keep, [1, 6, 24, 72, 168, 0], s.keepHours, hours);
  fill(max, [1, 2, 5, 10, 20, 50], s.maxGb, v => `${v} GB`);
  keep.disabled = max.disabled = false;
  const used = s.used >= 1e9 ? `${(s.used / 1e9).toFixed(1)} GB` : `${Math.ceil(s.used / 1e6)} MB`;
  state.textContent = `${save ? 'Saved. ' : ''}Converted MP4s are using ${used}.`;
}
keep.onchange = max.onchange = () => sync(true);
sync();
