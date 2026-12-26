// Where the keyboard is. A control loses it when it is blocked for a moment or drawn again. Without a mouse the player would then
// have to start at the top of the window.
let last;
const controls = item => [...item.querySelectorAll('button, input, select, summary')];
addEventListener('focusin', ({target}) => { last = target; });
addEventListener('pointerdown', () => { last = undefined; }, true);

/** Give the keyboard back to the control it was on, as soon as that one can be used again. */
export function keepFocus() {
  if (last && !last.disabled && document.activeElement === document.body) last.focus({preventScroll: true});
}
/** Draw a list of mods again. The keyboard stays on the same control of the same mod, or in the list if that mod is gone. */
export function redraw(list, ...nodes) {
  const item = list.contains(last) ? last.closest('[data-mod]') ?? list : undefined, index = item && controls(item).indexOf(last);
  list.replaceChildren(...nodes);
  if (item) {
    const same = item === list ? list : [...list.querySelectorAll('[data-mod]')].find(e => e.dataset.mod === item.dataset.mod);
    last = same ? controls(same)[index] : controls(list)[0];
  }
  keepFocus();
}
