/*
 * Menu groups and Overview shortcuts.
 *
 * Every page belongs to a menu group and stands with the rest of it, so each
 * heading appears once.  A target page joins the group of the page it follows.
 * Overview shortcuts are chosen by name: menu order does not change them, and
 * an optional page that is switched off is never offered.
 */
'use strict';
const assert = require('assert');
const fs = require('fs');
const vm = require('vm');

function element() {
    return { innerHTML: '', textContent: '', className: '', children: [], dataset: {}, style: {},
        classList: { add() {}, remove() {}, toggle() {}, contains() { return false; } },
        appendChild(c) { this.children.push(c); }, addEventListener() {}, setAttribute() {},
        querySelectorAll() { return []; }, querySelector() { return null; }, focus() {} };
}
function load(targetPages) {
    const elements = new Map();
    const storage = () => ({ getItem: () => null, setItem() {}, removeItem() {} });
    const ctx = vm.createContext({
        console, setTimeout, clearTimeout, URL,
        document: { title: '', body: element(), activeElement: null, addEventListener() {},
            querySelector(s) { if (!elements.has(s)) elements.set(s, element()); return elements.get(s); },
            querySelectorAll() { return []; }, createElement: element },
        window: { addEventListener() {} },
        location: { pathname: '/', hostname: 'echo', hash: '', host: 'echo', replace() {} },
        history: { pushState() {}, replaceState() {} },
        localStorage: storage(), sessionStorage: storage(),
        fetch: () => Promise.reject(new Error('startup fetch intentionally unavailable')),
        LIBREECHO_TARGET_PAGES: targetPages
    });
    vm.runInContext(fs.readFileSync('web/js/app.js', 'utf8'), ctx, { filename: 'app.js' });
    const run = code => vm.runInContext(code, ctx);
    const menu = () => {
        const nav = elements.get('#nav');
        nav.children = [];
        run('renderNav()');
        return nav.children.map(c => c.className === 'nav-heading' ? '# ' + c.textContent : c.dataset.page);
    };
    return { run, menu };
}

const shared = load([]);
const groups = JSON.parse(shared.run('JSON.stringify(navGroups)'));
const menu = shared.menu();
assert.strictEqual(menu[0], 'Overview', 'Overview comes first, above every heading');
assert.deepStrictEqual(menu.filter(x => x.startsWith('# ')), Object.values(groups).map(x => '# ' + x),
    'each group heading appears exactly once, in order');
assert(!menu.includes('Simulation'), 'Simulation stays out of the menu while it is off');
shared.run('state.features.simulation=true');
assert(shared.menu().includes('Simulation'), 'Simulation joins the menu when it is on');

for (const lang of ['en', 'de']) {
    const catalog = fs.readFileSync(`web/js/i18n-${lang}.js`, 'utf8');
    for (const id of Object.keys(groups)) assert(catalog.includes(`'nav.group.${id}'`), `${lang} names group ${id}`);
}

const render = async () => {};
const target = load([{ name: 'Hub', after: 'Bluetooth', render }, { name: 'Extra', after: 'Missing', render }]).menu();
assert.strictEqual(target[target.indexOf('Bluetooth') + 1], 'Hub');
assert.strictEqual(target[target.indexOf('Hub') + 1], '# ' + groups.services, 'a target page joins the group it follows');
assert.strictEqual(target[target.length - 1], 'Extra');
assert.strictEqual(target.filter(x => x.startsWith('# ')).length, Object.keys(groups).length);

(async () => {
    const app = load([]);
    app.run(`api=async path=>path==='/status'?{backend:'mock',device_state:'online',cpus:[]}:{}`);
    await app.run('overview()');
    const html = app.run('content.innerHTML');
    const cards = [...html.matchAll(/class="panel shortcut" data-page="([^"]+)"/g)].map(m => m[1]);
    assert.deepStrictEqual(cards, ['Timers', 'Nursery', 'Audio', 'Integrations', 'LED & Buttons', 'Network']);
    const pages = JSON.parse(app.run('JSON.stringify(navItems().map(([n])=>n))'));
    assert(cards.every(c => pages.includes(c)), 'every shortcut leads to a page in the menu');
    console.log('page structure: menu groups and Overview shortcuts: ok');
    process.exit(0);
})().catch(e => { console.error(e); process.exit(1); });
