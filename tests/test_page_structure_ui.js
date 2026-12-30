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
        window: { addEventListener() {}, LETimezone: { nameFor: () => 'UTC', label: x => x, browserName: () => 'UTC', posixFor: () => 'UTC0', options: () => '' } },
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
    const useApi = requests => {
        ctx.fixtureApi = async (path, options = {}) => {
            if (options.method) requests.push({ path, method: options.method, body: options.body });
            const data = { '/logs': { entries: [], capacity: 128 }, '/ui/preferences': { ui_theme: 'classic' },
                '/system/timezone': { timezone: 'UTC0', name: 'UTC', source: 'manual' },
                '/system/update': { current_slot: 'a', inactive_slot: 'b' }, '/local-services': { available: true, path_safe: true },
                '/led': { colour: { r: 0, g: 0, b: 0 }, profiles: {} }, '/light': { available: false } };
            return data[path] || {};
        };
        run('api=fixtureApi');
    };
    return { run, menu, useApi };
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

/* Pages that were split keep their old address. */
for (const [slug, page] of [['device', 'General'], ['system', 'Updates & Backup'], ['logs', 'Diagnostics'], ['updates-backup', 'Updates & Backup']]) {
    shared.run(`location.pathname='/${slug}'`);
    assert.strictEqual(shared.run('pageFromLocation()'), page, `/${slug} opens ${page}`);
}
for (const page of shared.menu().filter(x => !x.startsWith('# '))) {
    for (const lang of ['en', 'de']) {
        const catalog = fs.readFileSync(`web/js/i18n-${lang}.js`, 'utf8');
        for (const key of ['nav.', 'desc.']) assert(catalog.includes(`'${key}${page}'`), `${lang} has ${key}${page}`);
    }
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
    assert.deepStrictEqual(cards, ['Timers', 'Nursery', 'Audio', 'Assistant', 'LED & Buttons', 'Network']);
    const pages = JSON.parse(app.run('JSON.stringify(navItems().map(([n])=>n))'));
    assert(cards.every(c => pages.includes(c)), 'every shortcut leads to a page in the menu');
    /* Each moved panel is on exactly one page, and each feature is saved without touching the others. */
    const requests = [];
    app.run('render=async()=>{}');
    app.useApi(requests);
    const rendered = {};
    for (const [page, call] of [['General', 'devicePage()'], ['Updates & Backup', 'systemPage()'], ['Diagnostics', 'logsPage()'], ['Network', 'networkPage()'], ['LED & Buttons', 'ledPage()']]) {
        app.run(`state.page=${JSON.stringify(page)}`);
        await app.run(call);
        rendered[page] = app.run('content.innerHTML');
    }
    const home = { 'save-appearance': 'General', 'save-timezone': 'General', 'power-reboot': 'General',
        'power-reset': 'Updates & Backup', 'power-bootloader': 'Updates & Backup', 'restore': 'Updates & Backup',
        'export-diag': 'Diagnostics', 'save-features': 'Diagnostics', 'save-local-services': 'Diagnostics',
        'save-https': 'Network' };
    for (const [id, page] of Object.entries(home)) {
        assert.deepStrictEqual(Object.keys(rendered).filter(p => rendered[p].includes(`id="${id}"`)), [page], `${id} is on ${page} only`);
    }
    for (const [text, page] of [['Ambient light sensor', 'LED & Buttons'], ['Software and platform', 'Diagnostics'], ['hardware-card', 'Diagnostics']]) {
        assert.deepStrictEqual(Object.keys(rendered).filter(p => rendered[p].includes(text)), [page], `${text} is on ${page} only`);
    }
    app.run("$('#feature-https').checked=true;$('#feature-simulation').checked=true");
    requests.length = 0;
    await app.run("$('#save-https').onclick()");
    await app.run("$('#save-features').onclick()");
    assert.deepStrictEqual(requests.filter(x => x.method === 'PUT').map(x => x.body), ['{"https":true}', '{"simulation":true}']);
    app.run("state.page='Updates & Backup'");
    app.run("api=async()=>{throw new Error('Update service is unavailable')}");
    await app.run('systemPage()');
    const degraded = app.run('content.innerHTML');
    for (const text of ['Update service is unavailable', 'id="power-reset"', 'id="power-bootloader"', 'id="restore"']) {
        assert(degraded.includes(text), `a failed update request keeps ${text}`);
    }
    /* Long explanations are collapsed; warnings, consequences and live values are not. */
    assert.strictEqual(app.run("more('One <b>two</b>','Three')"),
        '<details class="help" data-help="One two"><summary>More info</summary><p class="muted">One <b>two</b></p><p class="muted">Three</p></details>');
    app.run("openHelp.add('One two')");
    assert(app.run("more('One <b>two</b>','Three')").includes('data-help="One two" open>'), 'a repaint keeps the block open');
    app.run('openHelp.clear()');
    const visible = html => html.replace(/<details class="help"[\s\S]*?<\/details>/g, '');
    for (const [page, text] of [['Network', 'Enabling LAN access exposes the API'], ['Network', 'Changes apply on the next restart.'],
        ['General', 'In use now:'], ['Diagnostics', 'secrets are redacted']]) {
        assert(rendered[page].includes(text), `${page} has: ${text}`);
        assert.strictEqual(visible(rendered[page]).includes(text), text !== 'secrets are redacted', `${page}: ${text}`);
    }
    for (const [page, html] of Object.entries(rendered)) {
        assert(!html.includes('more(`') && !html.includes("more('"), `${page} renders its help blocks`);
    }
    console.log('page structure: menu groups and Overview shortcuts: ok');
    process.exit(0);
})().catch(e => { console.error(e); process.exit(1); });
