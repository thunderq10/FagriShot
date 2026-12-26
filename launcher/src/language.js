// The language of the launcher window. It follows Windows until the player chooses one.
import {ar, arBackend, en} from './strings.js';

const tables = {en, ar};
const listeners = [];
const stored = () => { try { return localStorage.getItem('language'); } catch { return null; } };
export let language = tables[stored()] ? stored() : /^ar\b/i.test(navigator.language) ? 'ar' : 'en';
let plural = new Intl.PluralRules(language);

export function t(key, values = {}) {
  const text = tables[language][key] ?? en[key] ?? key;
  return text.replace(/\{(\w+)\}/g, (_, name) => values[name] ?? '');
}
export function amount(key, n, values = {}) {
  const table = tables[language], form = key + '.' + plural.select(n);
  return t(form in table ? form : key + '.other', {n, ...values});
}
// Messages of the backend and of Windows arrive in English, some with the program's name in front.
export function backend(message) {
  const text = String(message).replace(/^FagriShot: /, '').trim();
  if (language !== 'ar') return text;
  for (const [pattern, translated] of arBackend) {
    // A function is a sentence with its reason behind it, and the reason may have a translation of its own.
    if (pattern.test(text)) return text.replace(pattern, typeof translated === 'function' ? (_, reason) => translated(backend(reason)) : translated);
  }
  return text;
}
export function translatePage() {
  document.documentElement.lang = language;
  document.documentElement.dir = language === 'ar' ? 'rtl' : 'ltr';
  for (const e of document.querySelectorAll('[data-t]')) {
    if (e.dataset.t.endsWith('Html')) e.innerHTML = t(e.dataset.t);
    else e.textContent = t(e.dataset.t);
  }
  for (const e of document.querySelectorAll('[data-t-label]')) e.setAttribute('aria-label', t(e.dataset.tLabel));
}
export function onLanguage(listener) { listeners.push(listener); }
export function setLanguage(next) {
  language = next;
  plural = new Intl.PluralRules(next);
  try { localStorage.setItem('language', next); } catch { /* the choice then lasts for this window */ }
  translatePage();
  for (const listener of listeners) listener();
}
