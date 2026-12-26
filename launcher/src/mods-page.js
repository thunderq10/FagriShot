import {invoke} from '@tauri-apps/api/core';
import {getCurrentWebview} from '@tauri-apps/api/webview';
import {redraw} from './keyboard.js';
import {amount, backend, language, onLanguage, t} from './language.js';
import {ask, asking} from './question.js';

const id = key => document.getElementById(key);
const opened = new Set();
const watchers = [];
let data, offer, busy = false, blocked = true, stale = false, show = () => {}, message = null;

export function element(tag, className, text) {
  const e = document.createElement(tag);
  if (className) e.className = className;
  if (text !== undefined) e.textContent = text;
  return e;
}
export function button(label, action, name) {
  const e = element('button', '', label);
  e.type = 'button';
  if (name) e.setAttribute('aria-label', name);
  e.onclick = action;
  return e;
}
export function size(bytes) {
  const units = ['B', 'KB', 'MB', 'GB'];
  let step = 0;
  while (bytes >= 1024 && step < 3) { bytes /= 1024; step++; }
  return bytes.toFixed(step && bytes < 10 ? 1 : 0) + ' ' + units[step];
}
// A name can be in any script. Isolate it so that it cannot reorder the sentence around it.
export const isolated = name => '\u2068' + name + '\u2069';
function say(make) { message = make; id('mods-message').textContent = make ? make() : ''; }

// ---- the list

function badges(mod) {
  const list = [];
  if (!mod.files) list.push(['warn', 'mods.badgeOnlyCode', 'mods.onlyCode']);
  else {
    if (mod.code) list.push(['', 'mods.badgeCode', 'mods.code']);
    if (mod.in_game === 0) list.push(['warn', 'mods.badgeForeign', 'mods.foreign']);
  }
  return list;
}
function facts(mod) {
  const line = element('p', 'mod-facts');
  for (const text of [mod.version, mod.author && t('mods.by', {author: isolated(mod.author)}), amount('mods.files', mod.files), size(mod.size)]) {
    if (text) line.append(element('bdi', '', text));
  }
  return line;
}
function row(mod, index) {
  const item = element('li', 'card mod' + (mod.on ? '' : ' off'));
  item.dataset.mod = mod.id;
  const toggle = element('input', 'switch');
  toggle.type = 'checkbox';
  toggle.checked = mod.on;
  toggle.setAttribute('aria-label', t('mods.switch', {name: mod.name}));
  toggle.onchange = () => change({action: 'switch', id: mod.id, on: toggle.checked});
  const face = element(mod.picture ? 'img' : 'span', 'mod-picture', mod.picture ? undefined : [...mod.name][0]?.toUpperCase());
  if (mod.picture) { face.src = mod.picture; face.alt = ''; }
  const about = element('div', 'mod-about'), heading = element('h3');
  heading.append(element('bdi', '', mod.name));
  for (const [kind, label] of badges(mod)) heading.append(element('span', 'badge ' + kind, t(label)));
  about.append(heading, facts(mod));
  const notes = [...badges(mod).map(b => t(b[2])), ...mod.replaced.map(r => amount('mods.replaced', r.files, {name: isolated(r.name)}))];
  if (mod.combined) notes.push(amount('mods.combined', mod.combined));
  if (mod.arabic_title) notes.push(t('mods.arabicTitle'));
  if (mod.arabic_files) notes.push(amount('mods.replacedArabic', mod.arabic_files));
  const details = element('details'), remove = button(t('mods.remove'), () => removeMod(mod), t('mods.remove') + ' ' + mod.name);
  details.open = opened.has(mod.id);
  details.ontoggle = () => { if (details.open) opened.add(mod.id); else opened.delete(mod.id); };
  details.append(element('summary', '', t('mods.details')));
  if (mod.description) { const p = element('p', '', mod.description); p.dir = 'auto'; details.append(p); }
  for (const note of notes) details.append(element('p', '', note));
  const path = element('p', 'path', 'mods\\' + mod.id.replaceAll('/', '\\'));
  path.dir = 'ltr';
  const actions = element('div', 'row');
  if (mod.page) actions.append(button(t('mods.page'), () => invoke('open_page', {page: 'mod:' + mod.page}).catch(error => say(() => backend(error)))));
  actions.append(remove);
  details.append(path, actions);
  about.append(details);
  const order = element('div', 'mod-order');
  const up = button('\u2191', () => move(index, -1), t('mods.up', {name: mod.name})), down = button('\u2193', () => move(index, 1), t('mods.down', {name: mod.name}));
  order.append(up, down);
  toggle.disabled = busy;
  up.disabled = busy || !index;
  down.disabled = busy || index === data.mods.length - 1;
  remove.disabled = busy || blocked;
  remove.className = 'remove';
  item.append(toggle, face, about, order);
  return item;
}
function render() {
  for (const watcher of watchers) watcher();
  const mods = data?.mods ?? [], on = mods.filter(m => m.on && m.files).length;
  const arabic = id('arabic-text').checked;
  id('mods-enabled').checked = data?.enabled ?? true;
  id('mods-enabled').disabled = busy || !data;
  id('mods-summary').textContent = mods.length ? t('mods.summary', {on, total: mods.length}) : '';
  id('mods-order').textContent = mods.length > 1 || (mods.length && arabic) ? t(arabic ? 'mods.orderArabic' : 'mods.order') : '';
  redraw(id('mods-list'), ...mods.map(row));
  id('mods-list').classList.toggle('unused', data?.enabled === false);
  id('mods-empty').hidden = !data || mods.length > 0;
  for (const key of ['mods-add', 'mods-add-folder']) id(key).disabled = busy || blocked || !data;
  id('mods-refresh').disabled = busy;
  id('mods-progress').hidden = !busy;
  id('mods-message').textContent = message ? message() : '';
  id('setup-mods').hidden = !mods.length;
  id('setup-mods-text').textContent = data?.enabled === false ? t('setup.modsOff') : on ? amount('setup.modsOn', on) : t('setup.modsNone');
  renderOffer();
}

// ---- what a chosen file contains

function renderOffer() {
  const panel = id('mods-offer');
  panel.hidden = !offer;
  if (!offer) { panel.replaceChildren(); return; }
  const heading = element('h2', '', t('mods.offer', {source: isolated(offer.source)})), list = element('div', 'offers');
  for (const item of offer.offers) {
    const label = element('label', 'offer'), box = element('input'), text = element('div'), name = element('strong');
    label.dataset.mod = item.id;
    box.type = 'checkbox';
    box.checked = offer.chosen.has(item.id);
    box.disabled = busy || !item.files;
    box.onchange = () => { if (box.checked) offer.chosen.add(item.id); else offer.chosen.delete(item.id); renderOffer(); };
    name.append(element('bdi', '', item.name));
    text.append(name, facts(item));
    for (const [, , note] of badges(item)) text.append(element('p', '', t(note)));
    if (item.installed) text.append(element('p', '', t('mods.offerReplace')));
    label.append(box, text);
    list.append(label);
  }
  const add = button(t('mods.confirm'), install), cancel = button(t('mods.cancel'), discard), row = element('div', 'row');
  add.className = 'primary';
  add.id = 'mods-confirm';
  add.disabled = busy || blocked || !offer.chosen.size;
  cancel.disabled = busy;
  row.append(add, cancel);
  redraw(panel, heading, ...(offer.offers.length > 1 ? [element('p', '', t('mods.offerMany'))] : []), list, row);
}

// ---- requests

async function change(request, done, failed) {
  if (busy) return false;
  busy = true;
  render();
  try {
    const answer = await invoke('mods', {request});
    data = answer;
    if (done) done(answer);
    return true;
  } catch (error) {
    say(() => backend(error));
    failed?.(error);
    return false;
  } finally {
    busy = false;
    render();
    if (stale) { stale = false; refreshMods(); }
  }
}
function move(index, by) {
  const order = data.mods.map(m => m.id);
  order.splice(index + by, 0, ...order.splice(index, 1));
  change({action: 'order', order}).then(() => {
    // Keep the keyboard on the mod that moved.
    const buttons = id('mods-list').children[index + by]?.querySelectorAll('.mod-order button');
    [...buttons ?? []].sort((a, b) => a.disabled - b.disabled || (by > 0 ? -1 : 1))[0]?.focus();
  });
}
async function removeMod(mod) {
  if (!await ask(t('mods.confirmRemove', {name: isolated(mod.name)}), t('mods.remove')) || blocked) return;
  change({action: 'remove', id: mod.id}, () => say(() => t('mods.removed', {name: isolated(mod.name)})));
}
// A file of the player's or a download: show what is in it. Returns the problem, if there was one.
export async function receive(request, waiting) {
  if (busy || blocked) return undefined;
  await discard();
  say(waiting);
  let problem;
  const done = await change(request, answer => {
    const usable = answer.offer.offers.filter(o => o.files);
    offer = {...answer.offer, chosen: new Set(usable.length === 1 ? [usable[0].id] : [])};
    say(null);
  }, error => { problem = error; });
  if (!done) return problem;
  show();
  id('mods-offer').scrollIntoView({block: 'nearest'});
  id('mods-confirm')?.focus({preventScroll: true});
  return undefined;
}
export async function inspect(source, others = false) {
  if (!source) return;
  show();
  if (busy) return;           // The page shows what it is busy with.
  if (blocked) { say(() => t('mods.wait')); return; }
  const name = source.split(/[\\/]/).pop();
  const problem = await receive({action: 'inspect', source}, () => t('mods.reading', {source: isolated(name)}));
  if (others && !problem) say(() => t('mods.oneByOne', {source: isolated(name)}));
}
function install() {
  const {session, chosen} = offer;
  say(() => t('mods.adding'));
  change({action: 'install', session, picks: [...chosen]}, answer => {
    offer = undefined;
    const names = answer.added.map(isolated).join(language === 'ar' ? '، ' : ', ');
    say(() => t('mods.added', {names}));
  });
}
async function discard() {
  if (!offer || busy) return;
  const {session} = offer;
  offer = undefined;
  say(null);
  await change({action: 'discard', session});
}

export const modsBusy = () => busy || blocked;
export const modsWorking = () => busy;
export const installedPages = () => new Set((data?.mods ?? []).map(m => m.page).filter(Boolean));
export function blockMods(value) { if (blocked !== value) { blocked = value; render(); } }
// The Arabic text can be switched while a download runs. The list is then read again afterwards.
export function refreshMods() {
  if (busy) { stale = true; return Promise.resolve(false); }
  return change({action: 'list'});
}
export const onModsState = watcher => watchers.push(watcher);
export function bindMods(open) {
  show = open;
  id('mods-enabled').onchange = () => change({action: 'use', on: id('mods-enabled').checked});
  id('mods-refresh').onclick = () => { say(null); refreshMods(); };
  let picking = false;
  for (const [key, kind, title] of [['mods-add', 'mod-file', 'mods.pickFile'], ['mods-add-folder', 'mod-folder', 'mods.pickFolder']]) {
    id(key).onclick = async () => {
      if (picking) return;            // The picker takes a moment to open. A second click must not open a second one.
      picking = true;
      try { await inspect(await invoke('pick', {kind, title: t(title), filter: t('mods.pickKinds')})); }
      catch (error) { say(() => backend(error)); }
      finally { picking = false; }
    };
  }
  onLanguage(render);
  getCurrentWebview().onDragDropEvent(({payload}) => {
    const wanted = payload.type === 'enter' && payload.paths.length && !busy && !blocked && !asking();
    if (payload.type !== 'over') id('drop').hidden = !wanted;
    if (payload.type === 'drop' && payload.paths.length && !asking()) inspect(payload.paths[0], payload.paths.length > 1);
  }).catch(error => say(() => backend(error)));
  render();
}
