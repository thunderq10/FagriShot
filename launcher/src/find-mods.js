// Find mods: what players share on GameBanana. The site is asked only while this page is open.
import {invoke} from '@tauri-apps/api/core';
import {listen} from '@tauri-apps/api/event';
import {redraw} from './keyboard.js';
import {amount, backend, language, onLanguage, t} from './language.js';
import {button, element, installedPages, isolated, modsBusy, onModsState, receive, refreshMods, size} from './mods-page.js';

const id = key => document.getElementById(key);
const kinds = {files: ['good', 'find.files'], mixed: ['', 'find.mixed', 'find.mixedText'], code: ['warn', 'find.code', 'find.codeText'], unknown: ['', 'find.unknown', 'find.unknownText']};
const details = new Map();
let mods = [], more = false, page = 0, opened, loading = false, error, asked = 0, progress, message = null, wanted = {}, usable = null;

function day(seconds) {
  return seconds ? new Date(seconds * 1000).toLocaleDateString(language === 'ar' ? 'ar-u-nu-latn' : 'en', {year: 'numeric', month: 'short', day: 'numeric'}) : '';
}
function facts(values) {
  const line = element('p', 'mod-facts');
  for (const value of values) if (value) line.append(element('bdi', '', value));
  return line;
}

async function load(next) {
  const ticket = ++asked;
  if (!next) {
    mods = []; page = 0; opened = undefined; more = false;
    details.clear();
    // "Show more" continues this search, whatever is typed meanwhile.
    wanted = {sort: id('find-sort').value, text: id('find-text').value};
  }
  message = null;
  loading = true;
  error = undefined;
  render();
  try {
    const answer = await invoke('mods', {request: {action: 'find', page: page + 1, ...wanted}});
    if (ticket !== asked) return;
    const known = new Set(mods.map(m => m.id));
    mods = [...mods, ...answer.mods.filter(m => !known.has(m.id))];
    more = answer.more;
    page = answer.page;
  } catch (problem) { if (ticket === asked) error = problem; }
  finally { if (ticket === asked) { loading = false; render(); } }
}
function open(mod) {
  opened = opened === mod.id ? undefined : mod.id;
  render();
  if (opened === mod.id && !details.get(mod.id)?.files) look(mod);
}
async function look(mod) {
  details.set(mod.id, {});
  render();
  try { details.set(mod.id, await invoke('mods', {request: {action: 'about', id: mod.id}})); }
  catch (problem) { details.set(mod.id, {error: problem}); }
  render();
}
async function download(mod, file) {
  if (modsBusy()) return;
  progress = {file: file.id, name: mod.name, percent: 0};
  message = null;
  render();
  const problem = await receive({action: 'download', id: mod.id, file: file.id}, () => t('find.adding', {name: isolated(mod.name)}));
  progress = undefined;
  if (problem) {
    message = () => backend(problem);
    look(mod);                      // What is offered may have changed.
    refreshMods();                  // This also removes what a cancelled download left behind.
  }
  render();
}

const failed = problem => { message = () => backend(problem); render(); };
function progressBox() {
  const box = element('div', 'find-progress'), bar = element('progress');
  bar.id = 'find-bar';
  bar.max = 100;
  bar.value = progress.percent;
  bar.setAttribute('aria-label', t('find.downloading'));
  box.append(bar, button(t('find.cancel'), () => invoke('cancel_download').catch(failed)));
  return box;
}
function fileRow(mod, file) {
  const row = element('div', 'find-file'), text = element('div'), heading = element('strong'), [kind, label, note] = kinds[file.kind];
  heading.append(element('bdi', '', file.name));
  const line = element('div', 'row');
  line.append(heading, element('span', 'badge ' + kind, t(label)));
  text.append(line, facts([size(file.size), day(file.date)]));
  if (file.note) { const p = element('p', '', file.note); p.dir = 'auto'; text.append(p); }
  if (note) text.append(element('p', '', t(note)));
  if (!file.clean) text.append(element('p', '', t('find.notClean')));
  row.append(text);
  if (progress?.file === file.id) row.append(progressBox());
  else if (file.kind !== 'code' && /\.(zip|7z|rar)$/i.test(file.name)) {
    const get = button(t('find.download'), () => download(mod, file), t('find.download') + ' ' + file.name);
    get.className = file.kind === 'files' ? 'primary' : '';
    get.disabled = !file.clean || modsBusy();
    row.append(get);
  }
  return row;
}
function card(mod) {
  const item = element('li', 'card find'), picture = element(mod.picture ? 'img' : 'span', 'find-picture'), text = element('div'), heading = element('h3');
  item.dataset.mod = mod.id;
  if (mod.picture) { picture.src = mod.picture; picture.alt = ''; picture.loading = 'lazy'; }
  heading.append(element('bdi', '', mod.name));
  if (installedPages().has(mod.id)) heading.append(element('span', 'badge good', t('find.installed')));
  const toggle = button(t('mods.details'), () => open(mod), t('mods.details') + ' ' + mod.name);
  toggle.setAttribute('aria-expanded', String(opened === mod.id));
  text.append(heading, facts([mod.author && t('mods.by', {author: isolated(mod.author)}), mod.version, mod.category, day(mod.date), mod.likes && amount('find.likes', mod.likes)]));
  item.append(picture, text, toggle);
  if (opened === mod.id) {
    const about = details.get(mod.id), box = element('div', 'find-details');
    if (about?.files) {
      const words = element('p', 'find-text', about.description);
      words.dir = 'auto';
      box.append(words, ...about.files.map(file => fileRow(mod, file)));
      if (!about.files.length) box.append(element('p', '', t('find.noFiles')));
    } else box.append(element('p', '', about?.error ? backend(about.error) : t('find.loading')));
    box.append(button(t('find.page'), () => invoke('open_page', {page: 'mod:' + mod.id}).catch(failed)));
    item.append(box);
  }
  return item;
}
function render() {
  const text = id('find-text'), sort = id('find-sort'), chosen = sort.value || 'popular';
  text.placeholder = t('find.search');
  sort.replaceChildren(...['popular', 'updated', 'newest'].map(key => new Option(t('find.' + key), key)));
  sort.value = chosen;
  redraw(id('find-list'), ...mods.map(card));
  // The card of a download can be closed, or gone after a new search. The Cancel button stays.
  const running = progress && !id('find-list').querySelector('.find-progress');
  id('find-running').hidden = !running;
  redraw(id('find-running'), ...(running ? [element('span', '', t('find.adding', {name: isolated(progress.name)})), progressBox()] : []));
  id('find-more').hidden = !more || loading;
  id('find-status').textContent = message ? message() : error ? backend(error) : loading ? t('find.loading') : page && !mods.length ? t('find.none') : '';
  id('find-retry').hidden = !error;
}

export function showFind(visible) {
  id('mods-find').hidden = !visible;
  id('mods-installed').hidden = visible;
  id('tab-find').setAttribute('aria-selected', String(visible));
  id('tab-installed').setAttribute('aria-selected', String(!visible));
  id('tab-find').tabIndex = visible ? 0 : -1;
  id('tab-installed').tabIndex = visible ? -1 : 0;
  if (visible && !page && !loading) load();
  else if (visible) render();
}
export function bindFind() {
  for (const [key, other, visible] of [['tab-installed', 'tab-find', false], ['tab-find', 'tab-installed', true]]) {
    id(key).onclick = () => showFind(visible);
    id(key).onkeydown = event => { if (/^Arrow(Left|Right)$/.test(event.key)) id(other).focus(); };
  }
  id('tab-find').tabIndex = -1;
  id('find-form').onsubmit = event => { event.preventDefault(); message = null; load(); };
  id('find-sort').onchange = () => load();
  id('find-more').onclick = () => load(true);
  id('find-retry').onclick = () => load(page > 0);
  onLanguage(render);
  onModsState(() => {
    if (usable === modsBusy()) return;
    usable = modsBusy();
    if (!id('mods-find').hidden) render();
  });
  listen('mods-download', event => {
    const [done, whole] = String(event.payload).split(' ').map(Number);
    if (!progress) return;
    progress.percent = whole ? Math.floor(done * 100 / whole) : 0;
    if (id('find-bar')) id('find-bar').value = progress.percent;
  });
  render();
}
