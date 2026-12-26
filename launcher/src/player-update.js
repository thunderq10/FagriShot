// Look for a newer FagriShot and install it. The backend makes the new version ready; a helper then exchanges the files while
// this window is closed, and opens it again.
import {invoke} from '@tauri-apps/api/core';
import {listen} from '@tauri-apps/api/event';
import {keepFocus} from './keyboard.js';
import {backend, language, onLanguage, t} from './language.js';
import {modsWorking, onModsState} from './mods-page.js';

const id = key => document.getElementById(key);
let found, problem, notice, progress, checking = false, blocked = false, current = '', updateControls = () => {};

export const updateBusy = () => Boolean(progress);
export function blockUpdates(value) { blocked = value; show(); }

// The choice belongs to this window, as the language does.
const automatic = () => { try { return localStorage.getItem('updates') !== 'off'; } catch { return true; } };

function show() {
  const newer = Boolean(found?.newer), working = Boolean(progress), values = {version: found?.latest, current: found?.current, date: found?.published};
  id('update-note').hidden = !newer || working;
  id('update-install').hidden = !newer || !found.installable || working;
  id('update-install').disabled = blocked || checking || modsWorking();      // A mod that is being unpacked would keep files in use.
  for (const button of ['update-note', 'update-install']) id(button).textContent = newer ? t('update.to', values) : '';
  id('update-check').disabled = checking || working;
  // Some problems send the player to the download page.
  id('update-open').hidden = !newer && !problem;
  id('update-open').textContent = t(found?.installable && !problem ? 'update.news' : 'about.download');
  id('update-result').textContent = checking ? t('about.checking') : problem ? backend(problem) : working ? '' :
    found ? t(newer ? 'about.newer' : 'about.latest', values) : '';
  id('update-progress').hidden = !working;
  if (working) showProgress();
  id('update-notice').hidden = !notice;
  id('update-notice-text').textContent = notice ? notice() : '';
  keepFocus();
}

function showProgress() {
  const {step, done, whole} = progress, bar = id('update-bar'), measured = whole > 0 && (step === 'download' || step === 'unpack');
  const words = t('update.' + step);
  // A screen reader hears each step once, not every number.
  if (id('update-step').textContent !== words) id('update-step').textContent = words;
  id('update-amount').textContent = !measured ? '' : step === 'download' ?
    t('update.amount', {done: Math.floor(done / 1e6), size: Math.ceil(whole / 1e6)}) : Math.floor(done * 100 / whole) + '%';
  if (measured) bar.value = done * 100 / whole; else bar.removeAttribute('value');
  id('update-cancel').hidden = step === 'exchange';
  id('update-cancel').disabled = Boolean(progress.cancelled);
}

async function check(quietly) {
  if (checking || progress) return;
  checking = !quietly;
  problem = undefined;
  show();
  try { found = await invoke('updates'); }
  catch (error) { if (!quietly) problem = error; }      // Without a connection the window simply opens as always.
  finally { checking = false; show(); }
}

async function install() {
  if (progress || blocked) return;
  progress = {step: 'start'};
  problem = notice = undefined;
  updateControls();
  id('update-cancel').focus();          // The button that had the keyboard is hidden now.
  try {
    const {version} = await invoke('prepare_update');
    if (progress.cancelled) throw 'The download was cancelled.';        // Pressed in the last moment, when there was nothing left to stop.
    progress = {step: 'exchange'};
    show();
    // This window closes now. The one of the helper sets its text from left to right unless the text says otherwise.
    const text = t('update.window', {version});
    await invoke('install_update', {text: language === 'ar' ? '\u202b' + text + '\u202c' : text});
  } catch (error) {
    const keyboard = [document.body, id('update-cancel')].includes(document.activeElement);
    problem = error;
    progress = undefined;
    updateControls();
    if (keyboard) id('update-install').focus();
  }
}

/** Once at the start: tell what became of an update, then look for a newer version unless the player switched that off. */
export async function startUpdates(version) {
  current = version ?? '';
  try {
    const outcome = await invoke('update_outcome');
    if (outcome.failed) notice = () => t('update.failed', {reason: backend(outcome.failed), version: current});
    else if (outcome.updated) notice = () => t('update.done', {version: outcome.updated}) + (outcome.kept ? ' ' + t('update.kept', {folder: outcome.kept}) : '');
    // What the old version left is removed by a second call, which can take a while. What it says is known already.
    if (outcome.updated) invoke('update_outcome').catch(() => {});
  } catch { /* Another window of FagriShot is at it. */ }
  show();
  if (automatic()) await check(true);
}

export function bindUpdates(controls, open) {
  updateControls = controls;
  id('update-check').onclick = () => check(false);
  id('update-install').onclick = install;
  id('update-note').onclick = () => { open(); id(found.installable ? 'update-install' : 'update-open').focus(); };
  id('update-notice-close').onclick = () => { notice = undefined; show(); };
  id('update-cancel').onclick = async () => {
    progress.cancelled = true;
    showProgress();
    try { await invoke('cancel_download'); } catch (error) { problem = error; show(); }
    if (progress) { progress.cancelled = false; showProgress(); }
  };
  id('update-auto').checked = automatic();
  id('update-auto').onchange = () => {
    try { localStorage.setItem('updates', id('update-auto').checked ? 'on' : 'off'); } catch { /* the choice then lasts for this window */ }
  };
  listen('update-progress', event => {
    if (!progress || progress.step === 'exchange') return;
    const [step, done, whole] = String(event.payload).split(' ');
    progress = {...progress, step, done: Number(done), whole: Number(whole)};
    showProgress();
  });
  onLanguage(show);
  onModsState(show);
  show();
}
