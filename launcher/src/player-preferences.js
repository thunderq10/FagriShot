import {invoke} from '@tauri-apps/api/core';
import {backend, onLanguage, t} from './language.js';
import {refreshMods} from './mods-page.js';

const id = key => document.getElementById(key);
const field = key => id('graphics-' + key);
// Plain names stay as they are. The others are texts of the window.
const options = {
  window: {windowed: 'graphics.windowed', borderless: 'graphics.borderless', exclusive: 'graphics.exclusive'},
  output: {console: 'graphics.default', '720p': '1280 × 720', '1080p': '1920 × 1080', '1440p': '2560 × 1440',
    '2160p': '3840 × 2160 (4K)', window: 'graphics.windowSize', '2560x1080': '2560 × 1080',
    '3440x1440': '3440 × 1440', '5120x1440': 'graphics.wideNote'},
  scale: {'0': 'graphics.half', '0.33': '33%', '0.5': '50%', '0.59': '59%', '0.67': '67%',
    '0.75': '75%', '0.85': '85%', '1.0': 'graphics.native'},
  fps: {'30': 'graphics.fps30', '60': 'graphics.fps60', '120': 'graphics.fps120'},
  upscaler: {taau: 'graphics.taau', auto: 'graphics.auto', dlss: 'NVIDIA DLSS', fsr3: 'AMD FSR 3', xess: 'Intel XeSS', bilinear: 'graphics.bilinear'},
  reflections: {full: 'graphics.full', reduced: 'graphics.reduced', off: 'graphics.off'},
  ray_reflections: {off: 'graphics.raysOff', on: 'graphics.raysOn'},
};
const named = label => label.startsWith('graphics.') ? t(label) : label;
const keys = Object.keys(options);
let original, busy = false, blocked = true, arabic, message = null, arabicError;
function say(make) { message = make; id('graphics-message').textContent = make ? make() : ''; }

function scaleValue(data) { return data.fixed_render ? 'fixed' : data.scale; }
function changes() {
  if (!original) return {};
  return Object.fromEntries(keys.filter(key => field(key).value !== (key === 'scale' ? scaleValue(original) : original[key]))
    .map(key => [key, field(key).value]));
}
function controls() {
  id('graphics-open').disabled = blocked || busy;
  id('arabic-text').disabled = blocked || busy || !arabic || (!arabic.available && !arabic.enabled);
  for (const key of keys) field(key).disabled = blocked || busy || !original;
  id('graphics-save').disabled = blocked || busy || !Object.keys(changes()).length;
  id('graphics-close').disabled = busy;
}
export function blockPreferences(value) { blocked = value; controls(); }
export function preferencesBusy() { return busy; }

function describeSize() {
  const output = field('output').value, scale = field('scale').value;
  const whole = output === '2160p' && (scale === '0' || scale === '0.5' || scale === '1.0');
  id('graphics-size').textContent = t(scale === 'fixed' ? 'graphics.sizeFixed' :
    whole ? (scale === '1.0' ? 'graphics.sizeNative' : 'graphics.sizeHalf') : 'graphics.sizeNote');
}
function showGraphics(data, edited = {}) {
  original = data;
  for (const key of keys) {
    const select = field(key), selected = edited[key] ?? (key === 'scale' ? scaleValue(data) : data[key]);
    select.replaceChildren();
    for (const [value, label] of Object.entries(options[key])) {
      const missing = key === 'upscaler' && data.installed[value] === false;
      const option = new Option(missing ? t('graphics.missing', {name: named(label)}) : named(label), value);
      option.disabled = missing;
      select.add(option);
    }
    if (![...select.options].some(option => option.value === selected)) {
      select.add(new Option(selected === 'fixed' ? t('graphics.fixed', {value: data.fixed_render}) : t('graphics.custom', {value: selected}), selected));
    }
    select.value = selected;
  }
  id('graphics-vendor').textContent = t(data.installed.dlss ? 'graphics.dlssFound' : 'graphics.dlssMissing');
  describeSize();
  controls();
}
function showArabic(data, error) {
  arabic = data ?? arabic;
  arabicError = error;
  if (arabic) id('arabic-text').checked = arabic.enabled;
  id('arabic-coverage').textContent = error ? backend(error) : !arabic ? t('arabic.reading') :
    arabic.available ? [arabic.message, arabic.coverage || t('arabic.unknown')].filter(Boolean).map(backend).join(' ') :
    arabic.message ? backend(arabic.message) : t('arabic.missing');
  controls();
}
export async function loadArabic() {
  try { showArabic(await invoke('arabic_text', {enabled: null})); }
  catch (error) { showArabic(undefined, error); }
}
export function bindPreferences(updateControls) {
  function setBusy(value) { busy = value; updateControls(); }
  function close() {
    id('graphics-panel').hidden = true;
    id('graphics-open').setAttribute('aria-expanded', 'false');
    id('graphics-open').focus();
  }
  id('graphics-open').onclick = async () => {
    if (!id('graphics-panel').hidden) { close(); return; }
    original = undefined;
    id('graphics-panel').hidden = false;
    id('graphics-open').setAttribute('aria-expanded', 'true');
    say(() => t('graphics.loading'));
    setBusy(true);
    try { showGraphics(await invoke('graphics', {changes: {}})); say(null); }
    catch (error) { say(() => backend(error)); }
    finally {
      setBusy(false);
      id('graphics-panel').scrollIntoView({block: 'nearest'});
      field('output').focus({preventScroll: true});
    }
  };
  for (const key of keys) field(key).onchange = () => { describeSize(); say(null); controls(); };
  id('graphics-close').onclick = close;
  id('graphics-save').onclick = async () => {
    const edits = changes();
    setBusy(true);
    try {
      showGraphics(await invoke('graphics', {changes: edits}));
      say(() => t('graphics.saved'));
    } catch (error) { say(() => backend(error)); }
    finally { setBusy(false); }
  };
  id('arabic-text').onchange = async () => {
    const enabled = id('arabic-text').checked;
    setBusy(true);
    try { showArabic(await invoke('arabic_text', {enabled})); refreshMods(); }
    catch (error) { showArabic(undefined, error); }
    finally { setBusy(false); }
  };
  onLanguage(() => {
    if (original) showGraphics(original, changes());
    say(message);
    showArabic(undefined, arabicError);
  });
  showArabic();
}
