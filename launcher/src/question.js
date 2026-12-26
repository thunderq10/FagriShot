// A question before something that cannot simply be pressed again, in the window itself and in its language.
// window.confirm is no help here: the dialog plugin replaces it with a function that only promises an answer.
import {t} from './language.js';

const id = key => document.getElementById(key);
export const asking = () => id('question').open;

/** Whether the player agrees. Cancel and Escape are a no. */
export function ask(question, yes) {
  const box = id('question');
  if (box.open) return Promise.resolve(false);
  id('question-text').textContent = question;
  id('question-yes').textContent = yes;
  id('question-no').textContent = t('mods.cancel');
  box.returnValue = '';
  box.showModal();
  return new Promise(answer => { box.onclose = () => answer(box.returnValue === 'yes'); });
}
