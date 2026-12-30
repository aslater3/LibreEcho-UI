/*
 * Browser contract coverage for the collapsible sidebar.
 *
 * Collapsed, the menu shows icons only, so every item needs its own icon and a
 * hover title while its label stays in the DOM. The choice is kept per browser
 * and theme.js applies it before first paint. app.js runs against a stubbed DOM.
 */
'use strict';
const assert = require('assert');
const fs = require('fs');
const vm = require('vm');

function element() {
    const attrs = new Map();
    return { attrs, innerHTML: '', textContent: '', value: '', title: '', disabled: false, hidden: false,
        classList: { add() {}, remove() {}, toggle() {} }, style: {}, dataset: {}, children: [], onclick: null,
        addEventListener() {}, appendChild(c) { this.children.push(c); }, focus() {}, querySelectorAll() { return []; },
        setAttribute: (k, v) => attrs.set(k, String(v)), removeAttribute: k => attrs.delete(k),
        getAttribute: k => attrs.has(k) ? attrs.get(k) : null };
}
function storage(initial = {}) {
    const m = new Map(Object.entries(initial));
    return { getItem: k => m.has(k) ? m.get(k) : null, setItem: (k, v) => m.set(k, String(v)), removeItem: k => m.delete(k) };
}
const QUERY = '(min-width:761px) and (max-width:1100px)';
function browser(saved, narrow = false) {
    const media = { matches: narrow, listeners: [], addEventListener(type, f) { if (type === 'change') this.listeners.push(f); },
        resize(matches) { this.matches = matches; this.listeners.forEach(f => f()); } };
    const nodes = new Map(), root = element();
    const node = s => { if (!nodes.has(s)) nodes.set(s, element()); return nodes.get(s); };
    /* Clearing innerHTML in renderNav() empties the real menu; mirror that here. */
    Object.defineProperty(node('#nav'), 'innerHTML', { set() { this.children = []; }, get() { return ''; } });
    const context = { console, URL, document: { title: '', documentElement: root, body: element(), querySelector: node,
            querySelectorAll: s => s === '.nav-item' ? node('#nav').children : [], createElement: element, addEventListener() {} },
        localStorage: storage(saved), sessionStorage: storage(),
        location: { pathname: '/', hash: '', host: 'fake-device', replace() {} }, history: { pushState() {}, replaceState() {} },
        setTimeout: () => 0, clearTimeout() {}, confirm: () => false, prompt: () => '',
        fetch: () => Promise.reject(new Error('fetch intentionally unavailable')) };
    context.window = { addEventListener() {}, fetch: null,
        matchMedia: q => { assert.strictEqual(q, QUERY, 'app.js and theme.js use the same width range'); return media; } };
    vm.createContext(context);
    return { context, root, node, media, run: f => vm.runInContext(fs.readFileSync(f, 'utf8'), context, { filename: f }) };
}

/* Expanded by default; the button collapses and expands, and saves the choice. */
const b = browser();
b.run('web/js/app.js');
vm.runInContext('renderNav()', b.context);
const items = b.node('#nav').children, button = b.node('#sidebar-toggle'), link = b.node('.github-card');
assert(items.length > 10, 'the menu is rendered');
assert.strictEqual(b.root.getAttribute('data-sidebar'), null, 'the sidebar starts expanded');
assert(items.every(i => i.title === ''), 'expanded items show their label, so they need no title');
button.onclick();
assert.strictEqual(b.root.getAttribute('data-sidebar'), 'collapsed');
assert.strictEqual(b.context.localStorage.getItem('libreecho-sidebar'), 'collapsed');
assert.strictEqual(button.getAttribute('aria-label'), 'Expand sidebar');
assert(items.every(i => i.title === i.dataset.page), 'collapsed items name themselves on hover');
assert(items.every(i => i.innerHTML.includes('<span>')), 'labels stay in the DOM for screen readers');
assert.strictEqual(link.title, 'View on GitHub');
vm.runInContext('renderNav()', b.context);
assert(b.node('#nav').children.every(i => i.title), 'titles survive a menu re-render');
button.onclick();
assert.strictEqual(b.root.getAttribute('data-sidebar'), null);
assert.strictEqual(b.context.localStorage.getItem('libreecho-sidebar'), 'expanded');
assert.strictEqual(button.getAttribute('aria-label'), 'Collapse sidebar');

/* A saved choice also labels the button and the items on the next visit. */
const again = browser({ 'libreecho-sidebar': 'collapsed' });
again.run('web/js/app.js');
vm.runInContext('renderNav()', again.context);
assert.strictEqual(again.node('#sidebar-toggle').getAttribute('aria-label'), 'Expand sidebar');
assert(again.node('#nav').children.every(i => i.title), 'a saved collapsed menu has titles');

/* Without a saved choice the sidebar follows the window; using the button ends that. */
const auto = browser({}, true), shown = () => auto.root.getAttribute('data-sidebar');
auto.run('web/js/app.js');
vm.runInContext('renderNav()', auto.context);
assert.strictEqual(shown(), 'collapsed', 'a narrow window starts collapsed');
assert.strictEqual(auto.context.localStorage.getItem('libreecho-sidebar'), null, 'automatic collapsing is not saved as a choice');
auto.media.resize(false);
assert.strictEqual(shown(), null, 'a wider window expands again');
auto.media.resize(true);
assert.strictEqual(shown(), 'collapsed');
auto.node('#sidebar-toggle').onclick();
assert.strictEqual(shown(), null, 'the button expands a narrow window');
auto.media.resize(false);
auto.media.resize(true);
assert.strictEqual(shown(), null, 'the choice survives resizing');

/* theme.js runs in <head>, so the state is right before first paint. */
for (const [saved, narrow, expected] of [['collapsed', false, 'collapsed'], ['collapsed', true, 'collapsed'], ['expanded', false, null],
    ['expanded', true, null], ['junk', false, null], [undefined, false, null], [undefined, true, 'collapsed']]) {
    const early = browser(saved === undefined ? {} : { 'libreecho-sidebar': saved }, narrow);
    early.run('web/js/theme.js');
    assert.strictEqual(early.root.getAttribute('data-sidebar'), expected, `saved choice "${saved}", narrow ${narrow}`);
}

/* Without labels a shared icon would be ambiguous, and a missing one invisible. */
const html = fs.readFileSync('web/index.html', 'utf8');
const icons = vm.runInContext('items', b.context).map(i => i[1]);
assert.strictEqual(new Set(icons).size, icons.length, 'every menu item has its own icon');
icons.forEach(i => assert(html.includes(`<symbol id="${i}"`), `icon ${i} exists`));
for (const lang of ['en', 'de']) {
    const catalog = fs.readFileSync(`web/js/i18n-${lang}.js`, 'utf8');
    for (const key of ['sidebar.collapse', 'sidebar.expand']) assert(catalog.includes(`'${key}'`), `${lang} has ${key}`);
}
console.log('collapsible sidebar: ok');
