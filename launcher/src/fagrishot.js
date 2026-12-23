import {invoke} from '@tauri-apps/api/core';
import {getVersion} from '@tauri-apps/api/app';
import {listen} from '@tauri-apps/api/event';
import './fagrishot.css';
import {backend, language, onLanguage, setLanguage, t, translatePage} from './language.js';
import {bindFind, showFind} from './find-mods.js';
import {bindMods, blockMods, refreshMods} from './mods-page.js';
import {bindPreferences, blockPreferences, loadArabic, preferencesBusy} from './player-preferences.js';

const q = id => document.getElementById(id);
const headings = {setup:'nav.setup', mods:'nav.mods', data:'nav.data', about:'title.about'};
let status, page = 'setup', phase, feedback, update;
let loadedLocations = false;
let active;
let picking = false;

// Texts that appear while the window is open are kept as functions, so that they follow the language.
function say(make) { feedback = make; q('feedback').textContent = make ? make() : ''; }

function navigate(next) {
  page = next;
  q('title').textContent = t(headings[page]);
  for (const section of document.querySelectorAll('main section')) section.hidden = section.id !== page;
  for (const button of document.querySelectorAll('nav [data-page]')) {
    button.setAttribute('aria-current', button.dataset.page === page ? 'page' : 'false');
  }
}

function controls() {
  const externalBusy = !status || Boolean(active) || picking;
  blockPreferences(externalBusy);
  blockMods(externalBusy);
  const blocked = externalBusy || preferencesBusy();
  const exefs = q('exefs').value;
  const romfs = q('romfs').value;
  const bothEntered = Boolean(exefs.trim() && romfs.trim());
  const selected = (status?.locations_saved || status?.locations_detected) && exefs === status.exefs && romfs === status.romfs;
  const needsRepair = Boolean(status?.settings_warning);
  for (const button of document.querySelectorAll('[data-action],[data-pick]')) {
    button.disabled = blocked;
  }
  q('build-code').disabled = blocked || !bothEntered || !status?.build_available || Boolean(status?.setup_error || status?.cpu_error);
  q('play').disabled = blocked || needsRepair || Boolean(status?.cpu_error) || !selected || !bothEntered || status?.play_ready !== true;
  q('restore').disabled = q('snapshot').disabled = blocked || !q('snapshot').value;
  q('exefs').disabled = q('romfs').disabled = blocked;
  q('cancel').hidden = !active?.canCancel;
  q('cancel').disabled = !active?.canCancel || active.cancelPending;
  if (status) {
    q('input-state').textContent = t('state.' + (!exefs.trim() && !romfs.trim() ? 'both' :
      !exefs.trim() ? 'exefs' : !romfs.trim() ? 'romfs' :
      !selected ? 'new' : status.play_ready ? 'ready' : !status.exefs_present ? 'noExefs' :
      !status.romfs_present ? 'noRomfs' : status.locations_detected ? 'detected' : 'found'));
    q('play').classList.toggle('primary', status.play_ready === true);
    q('build-code').classList.toggle('primary', status.play_ready !== true);
    q('build-help').textContent = t(status.play_ready ? 'setup.helpReady' : !status.build_available ? 'setup.helpPackage' :
      status.exe_built ? 'setup.helpRebuild' : 'setup.helpBuild');
  }
}

// A backup is named after its time in UTC, such as 20261126T102006838211Z-78a53bb3. Players see it in their own time.
function backupTime(id) {
  const part = /^(\d{4})(\d\d)(\d\d)T(\d\d)(\d\d)(\d\d)\d*Z-/.exec(id)?.slice(1).map(Number);
  if (!part) return id;
  return new Date(Date.UTC(part[0], part[1] - 1, ...part.slice(2))).toLocaleString(language === 'ar' ? 'ar-u-nu-latn' : 'en', {dateStyle: 'medium', timeStyle: 'medium'});
}
function showBackups() {
  const snapshots = q('snapshot'), previous = snapshots.value;
  snapshots.replaceChildren(...[...status.backup_ids].reverse().map(id => new Option(backupTime(id), id)));
  if (status.backup_ids.includes(previous)) snapshots.value = previous;
  if (!snapshots.options.length) snapshots.add(new Option(t('data.none'), ''));
}

async function refresh(reloadLocations = false) {
  const next = await invoke('overview');
  for (const key of ['exefs','romfs']) {
    const previous = status?.locations_saved || status?.locations_detected ? status[key] : '';
    if (!loadedLocations || reloadLocations || q(key).value === previous) {
      q(key).value = next.locations_saved || next.locations_detected ? next[key] : '';
    }
  }
  loadedLocations = true;
  status = next;
  for (const key of ['settings','saves','mods','logs']) q('loc-'+key).textContent = status[key];
  q('settings-warning').textContent = [status.settings_warning, status.setup_error, status.cpu_error].filter(Boolean).map(backend).join(' ');
  q('settings-warning').hidden = !q('settings-warning').textContent;
  showBackups();
  q('retry').hidden = true;
  controls();
}

function statusFailed(error) {
  status = undefined;
  q('settings-warning').textContent = backend(error);
  q('settings-warning').hidden = false;
  say(() => t('activity.noStatus'));
  q('retry').hidden = false;
  controls();
}

function log(line) {
  const out = q('output');
  out.append(document.createTextNode(line+'\n'));
  while (out.childNodes.length > 400) out.firstChild.remove();
  out.scrollTop = out.scrollHeight;
  if (active?.action === 'build-and-prepare') {
    const step = /^\[setup (\d+)\/(\d+)\]\s+(.+)$/.exec(line);
    if (step) { phase = step; showPhase(); }
  }
}

function showPhase() {
  q('build-phase').textContent = phase ? t('build.step', {step: phase[1], steps: phase[2], phase: backend(phase[3])}) : t('build.starting');
}

async function run(action) {
  const trigger = document.querySelector(`[data-action="${action}"]`);
  if (active || trigger.disabled) return;
  const backupId = q('snapshot').value;
  if (action === 'restore' && !window.confirm(t('data.confirm', {id: backupTime(backupId)}))) return;
  active = {action, canCancel:false, cancelPending:false};
  const building = action === 'build-and-prepare';
  q('build-progress').hidden = !building;
  phase = undefined;
  showPhase();
  controls();
  say(() => t(action === 'play' ? 'activity.opening' : 'activity.running'));
  q('output').replaceChildren();
  try {
    await invoke('action',{action, exefs:q('exefs').value, romfs:q('romfs').value, backupId});
    if (building || action === 'play') q('direct-play-error').hidden = true;
    if (building || ['restore','backup','backups'].includes(action)) {
      try { await refresh(building); } catch (error) { statusFailed(error); return; }
    }
    const built = building && status?.play_ready;
    say(() => t(built ? 'activity.built' : 'activity.finished'));
  } catch (error) {
    say(() => backend(error));
    if (building || action === 'play') {
      try { await refresh(); } catch (refreshError) { statusFailed(refreshError); log(String(error)); }
    }
  } finally { active = undefined; q('build-progress').hidden = true; controls(); }
}

for (const button of document.querySelectorAll('[data-page]')) button.onclick = () => navigate(button.dataset.page);
for (const button of document.querySelectorAll('[data-action]')) button.onclick = () => run(button.dataset.action);
for (const key of ['exefs','romfs']) q(key).oninput = controls;
for (const button of document.querySelectorAll('[data-pick]')) button.onclick = async () => {
  if (button.disabled) return;
  picking = true;
  controls();
  try {
    const value = await invoke('pick',{kind:button.dataset.pick});
    if (value) q(button.dataset.pick.toLowerCase()).value = value;
  } catch (error) { say(() => backend(error)); }
  finally { picking = false; controls(); }
};
q('cancel').onclick = async () => {
  const operation = active;
  if (!operation?.canCancel || operation.cancelPending) return;
  operation.cancelPending = true;
  controls();
  try {
    if (await invoke('cancel') && active === operation) {
      operation.canCancel = false;
      say(() => t('activity.cancelling'));
    }
  } catch (error) {
    if (active === operation) say(() => backend(error));
  } finally {
    operation.cancelPending = false;
    controls();
  }
};
let logListener, cancelListener;
async function loadStatus() {
  q('retry').disabled = true;
  try {
    logListener ??= await listen('build-line', event => log(String(event.payload)));
    cancelListener ??= await listen('action-cancellable', event => {
      if (active?.action === event.payload) { active.canCancel = true; controls(); }
    });
    await refresh();
    say(null);
  } catch (error) { statusFailed(error); }
  finally { q('retry').disabled = false; }
}
q('retry').onclick = loadStatus;
for (const button of document.querySelectorAll('[data-open]')) {
  button.onclick = () => invoke('open_folder', {folder: button.dataset.open}).catch(error => say(() => backend(error)));
}
for (const button of document.querySelectorAll('[data-link]')) {
  button.onclick = () => invoke('open_page', {page: button.dataset.link}).catch(error => say(() => backend(error)));
}
function showUpdate() {
  q('update-open').hidden = !update?.newer;
  q('update-result').textContent = !update ? '' : update.checking ? t('about.checking') : update.error ? backend(update.error) :
    t(update.newer ? 'about.newer' : 'about.latest', {version: update.latest, current: update.current, date: update.published});
}
q('update-check').onclick = async () => {
  q('update-check').disabled = true;
  update = {checking: true};
  showUpdate();
  try { update = await invoke('updates'); }
  catch (error) { update = {error}; }
  finally { q('update-check').disabled = false; showUpdate(); }
};
function showLanguage() {
  // The button names the other language in that language.
  q('language').textContent = language === 'ar' ? 'English' : 'العربية';
  q('language').lang = language === 'ar' ? 'en' : 'ar';
  for (const button of document.querySelectorAll('#data [data-open]')) {
    button.setAttribute('aria-label', t('data.openFolder', {name: t('data.' + button.dataset.open)}));
  }
}
q('language').onclick = () => setLanguage(language === 'ar' ? 'en' : 'ar');
onLanguage(() => {
  navigate(page);
  showLanguage();
  showPhase();
  showUpdate();
  say(feedback);
  if (status) showBackups();
  controls();
});
translatePage();
showLanguage();
bindPreferences(controls);
bindMods(() => { navigate('mods'); showFind(false); });
bindFind();
q('mods-find-first').onclick = () => showFind(true);
loadArabic().then(refreshMods);
navigate('setup');
controls();
getVersion().then(version => {
  for (const label of document.querySelectorAll('[data-version]')) label.textContent = version;
}).catch(error => log(String(error)));
invoke('startup_play_error').then(error => {
  if (error) {
    q('play-diagnostic').textContent = error;
    q('direct-play-error').hidden = false;
  }
}).catch(error => log(String(error)));
loadStatus();
