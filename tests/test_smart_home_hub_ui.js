/*
 * Target pages and the Lidar Smart Home Hub page.
 *
 * Shared builds load an empty web/js/target.js and their menu is unchanged.
 * The Lidar image overlays target.js; its Smart Home Hub page joins the menu
 * after Bluetooth, keeps radio modes locked until the stock firmware backup
 * exists, needs Thread firmware before Thread can be chosen, and shows
 * device-reported text only as escaped text.  app.js runs against a stubbed
 * DOM, as in the other UI contract tests.
 */
'use strict';
const assert = require('assert');
const fs = require('fs');
const vm = require('vm');

function classes() { return { add() {}, remove() {}, toggle() {}, contains() { return false; } }; }
function element(id) {
    return { id, innerHTML: '', textContent: '', value: '', disabled: false, hidden: false,
        classList: classes(), style: {}, dataset: {}, onclick: null, onchange: null,
        title: '', addEventListener() {}, appendChild() {}, setAttribute() {},
        insertAdjacentHTML(_, html) { this.inserted = (this.inserted || '') + html; },
        querySelectorAll() { return []; }, querySelector() { return null; }, focus() {} };
}
const elements = new Map();
const sprite = element('sprite');
globalThis.document = {
    title: '',
    head: element('head'),
    querySelector(s) {
        if (s === '.sprite') return sprite;
        if (s.startsWith('#')) {
            const id = s.slice(1);
            if (!elements.has(id)) elements.set(id, element(id));
            return elements.get(id);
        }
        return null;
    },
    getElementById(id) { return id === 'hub' && sprite.inserted ? {} : null; },
    querySelectorAll() { return []; },
    createElement: tag => element(tag),
    addEventListener() {}, body: element('body'), activeElement: null
};
globalThis.window = { addEventListener() {} };
globalThis.location = { pathname: '/', hostname: 'echo-plus', hash: '', host: 'fake-device', replace() {} };
globalThis.history = { pushState() {}, replaceState() {} };
function storage() {
    const m = new Map();
    return { getItem: k => m.get(k) || null, setItem: (k, v) => m.set(k, String(v)),
        removeItem: k => m.delete(k), clear: () => m.clear() };
}
globalThis.localStorage = storage();
globalThis.sessionStorage = storage();
globalThis.confirm = () => false;
globalThis.prompt = () => '';
globalThis.fetch = () => Promise.reject(new Error('startup fetch intentionally unavailable'));
globalThis.URL = { createObjectURL: () => 'blob:unused', revokeObjectURL() {} };

const html = fs.readFileSync('web/index.html', 'utf8');
assert(html.indexOf('/js/target.js') > 0 && html.indexOf('/js/target.js') < html.indexOf('/js/app.js'),
    'target.js loads before app.js so its pages exist when the menu is built');

const target = process.argv[2] || 'shared';
vm.runInThisContext(fs.readFileSync(target === 'lidar'
    ? 'src/adapter/targets/lidar/web/js/target.js' : 'web/js/target.js', 'utf8'), { filename: 'target.js' });
vm.runInThisContext(fs.readFileSync('web/js/app.js', 'utf8'), { filename: 'app.js' });
const names = vm.runInThisContext('navItems()').map(([name]) => name);

if (target === 'shared') {
    assert(!names.includes('Smart Home Hub'), 'shared builds have no Smart Home Hub page');
    assert.strictEqual(vm.runInThisContext('targetPages').length, 0);
    console.log('target pages: shared build menu unchanged: ok');
    process.exit(0);
}

assert.strictEqual(names[names.indexOf('Bluetooth') + 1], 'Smart Home Hub', 'page follows Bluetooth');
assert.strictEqual(vm.runInThisContext("pageSlug('Smart Home Hub')"), 'smart-home-hub');
assert(sprite.inserted.includes('<symbol id="hub"'), 'the page brings its own menu icon');

const state = vm.runInThisContext('state');
const content = vm.runInThisContext('content');
const page = vm.runInThisContext("targetPage('Smart Home Hub')");
assert(page && typeof page.render === 'function');

function hub(overrides) {
    return Object.assign({
        radio: 'off', zigbee_port: 6638, status: null, chunk_bytes: 8192, max_firmware_bytes: 1048576,
        firmware: { stock: { present: false }, zigbee: { present: false }, thread: { present: false } }
    }, overrides);
}
async function show(data, network) {
    globalThis.__calls = [];
    vm.runInThisContext(`api = async (path, options) => {
        globalThis.__calls.push([path, options]);
        if (path === '/radio/zigbee-map') {
            if (!globalThis.__network) throw new Error('no map endpoint');
            return globalThis.__network;
        }
        return globalThis.__hub;
    }`);
    globalThis.__hub = data;
    globalThis.__network = network;
    state.page = 'Smart Home Hub';
    state.renderGeneration = 7;
    await page.render();
    return content.innerHTML;
}
/* In Zigbee mode the page refreshes its map every 15 s; record the timers
 * instead of waiting for them. */
vm.runInThisContext(`globalThis.__timers = [];
    setTimeout = (fn, ms) => { globalThis.__timers.push([fn, ms]); return globalThis.__timers.length; };
    clearTimeout = () => {};`);
const radio = (out, mode) => out.match(new RegExp(`<input type="radio" name="hub-mode" value="${mode}"[^>]*>`))[0];

(async () => {
    /* No backup yet: only Off can be chosen and the reason is shown. */
    let out = await show(hub());
    assert(/disabled/.test(radio(out, 'zigbee')) && /disabled/.test(radio(out, 'thread')));
    assert(!/disabled/.test(radio(out, 'off')) && /checked/.test(radio(out, 'off')));
    assert(out.includes('Waiting for the stock firmware backup.'));
    assert(out.includes('The hub service has not reported yet'));
    assert(!out.includes('id="hub-download-stock"'));

    /* Backup present: Zigbee opens, Thread still waits for firmware. */
    const sha = 'a'.repeat(64);
    out = await show(hub({ firmware: { stock: { present: true, size: 186480, sha256: sha },
        zigbee: { present: false }, thread: { present: false } } }));
    assert(!/disabled/.test(radio(out, 'zigbee')) && /disabled/.test(radio(out, 'thread')));
    assert(out.includes('Upload Thread firmware first.'));
    assert(out.includes('id="hub-download-stock"') && out.includes('182.1 KiB'));

    /* Running Zigbee: status, bridge address, pending-restart note, and the
       device's message reaches the page as text only. */
    out = await show(hub({ radio: 'thread', status: { mode: 'zigbee', state: 'running', firmware: 'zigbee-ncp',
        message: '<img src=x onerror=alert(1)>', bridge_port: 6638 },
        firmware: { stock: { present: true, size: 10, sha256: sha }, zigbee: { present: false },
            thread: { present: true, size: 20, sha256: sha } } }));
    assert(!/disabled/.test(radio(out, 'thread')) && /checked/.test(radio(out, 'thread')));
    assert(out.includes('socket://echo-plus:6638'));
    assert(out.includes('Restart to apply'));
    assert(!out.includes('<img') && out.includes('&lt;img'));
    assert(out.includes('id="hub-remove-thread"'));
    // The server's CSP is style-src 'self': injected <style> or style="" is
    // silently dropped on the device, so the page's rules must live in app.css.
    const csp = fs.readFileSync('src/http_server.c', 'utf8');
    assert(/style-src 'self'/.test(csp) && !/style-src[^;"]*unsafe-inline/.test(csp));
    const page = fs.readFileSync('src/adapter/targets/lidar/web/js/target.js', 'utf8');
    assert(!/<style|style=|\.style\./.test(page), 'target.js must not use inline styles');
    const css = fs.readFileSync('web/css/app.css', 'utf8');
    for (const cls of ['.hub-firmware{', '.hub-mode small', '.hub-note{']) assert(css.includes(cls), cls);
    console.log('target pages: Lidar Smart Home Hub menu, locks and status: ok');

    /* ---- Zigbee network map ---------------------------------------- */
    const zigbeeHub = hub({ radio: 'zigbee', status: { mode: 'zigbee', state: 'running', firmware: 'zigbee-ncp',
        message: 'Zigbee NCP bridge on port 6638', bridge_port: 6638 },
        firmware: { stock: { present: true, size: 10, sha256: sha }, zigbee: { present: false }, thread: { present: false } } });

    /* Off or Thread: no map, and the map endpoint is not called. */
    out = await show(hub({ firmware: { stock: { present: true, size: 10, sha256: sha },
        zigbee: { present: false }, thread: { present: false } } }));
    assert(!out.includes('id="zb-network"'));
    assert(!globalThis.__calls.some(([p]) => p === '/radio/zigbee-map'));

    /* Zigbee running but the bridge has not written a map yet. */
    out = await show(zigbeeHub, { map: null, map_age: -1, labels: {} });
    assert(out.includes('id="zb-network"') && out.includes('Waiting for the Zigbee bridge'));
    assert(!out.includes('<svg class="zb-map"'));
    /* A failing map request still renders the rest of the page. */
    out = await show(zigbeeHub, null);
    assert(out.includes('Waiting for the Zigbee bridge') && out.includes('Stock Zigbee backup'));
    /* Only the speaker so far. */
    out = await show(zigbeeHub, { map: { format: 1, now: 50, ezsp: 7, stack: '6.5.3.0', frames: 3,
        nodes: [{ nwk: '0x0000', ieee: '04:cd:15:ff:fe:e4:45:99', type: 'coordinator', seen: 0, left: false }],
        links: [] }, map_age: 2, labels: {} });
    assert(out.includes('0 devices seen') && out.includes('EmberZNet 6.5.3.0, EZSP 7'));
    assert(out.includes('No devices heard yet.'));

    /* A real-shaped network:
     *   lamp (router, direct), plug (router, via lamp per its route record),
     *   sensor (end device, child of plug per plug's neighbour table),
     *   ghost (seen only in a neighbour table), loop A<->B (parents point at
     *   each other), a hostile label and model string, and one that left. */
    const map = { format: 1, now: 1000, ezsp: 7, stack: '6.5.3.0', frames: 120, nodes: [
        { nwk: '0x0000', ieee: '04:cd:15:ff:fe:e4:45:99', type: 'coordinator', seen: 0, left: false },
        { nwk: '0x9772', ieee: '00:1e:5e:09:02:31:f4:e4', type: 'router', seen: 990, left: false,
          lqi: 255, rssi: -33, manufacturer: 'Computime', model: 'SLP2b', route: [] },
        { nwk: '0x1111', ieee: 'aa:aa:aa:aa:aa:aa:aa:aa', type: 'router', seen: 900, left: false,
          lqi: 210, rssi: -50, model: '<script>x</script>', route: ['0x9772'] },
        { nwk: '0x2222', ieee: 'bb:bb:bb:bb:bb:bb:bb:bb', type: 'end_device', seen: 400, left: false, lqi: 60, rssi: -88 },
        { nwk: '0x3333', ieee: 'cc:cc:cc:cc:cc:cc:cc:cc', type: 'end_device', seen: 0, left: false },
        { nwk: '0x4444', ieee: null, type: 'router', seen: 10, left: false },
        { nwk: '0x5555', ieee: null, type: 'router', seen: 10, left: false },
        { nwk: '0x6666', ieee: 'dd:dd:dd:dd:dd:dd:dd:dd', type: 'end_device', seen: 950, left: true }
      ], links: [
        { from: '0x1111', to: '0x2222', relation: 1, seen: 900, lqi: 150 },
        { from: '0x1111', to: '0x9772', relation: 2, seen: 900, lqi: 200 },
        { from: '0x9772', to: '0x3333', relation: 1, seen: 900, lqi: 90 },
        { from: '0x4444', to: '0x5555', relation: 0, seen: 5 },
        { from: '0x5555', to: '0x4444', relation: 0, seen: 5 }
      ] };
    const labels = { '00:1e:5e:09:02:31:f4:e4': 'Small Lamp', 'bb:bb:bb:bb:bb:bb:bb:bb': '<b>Hall</b>' };
    out = await show(zigbeeHub, { map, map_age: 30, labels });
    assert(out.includes('7 devices seen'));
    assert(out.includes('<svg class="zb-map"') && out.includes('aria-label="Zigbee network map, 8 devices"'));
    // Labels and device strings are text only.
    assert(!out.includes('<script>') && out.includes('&lt;script&gt;'));
    assert(!out.includes('<b>Hall') && out.includes('&lt;b&gt;Hall'));
    // Names: label, then manufacturer + model, then the short address.
    assert(out.includes('<strong>Small Lamp</strong>'));
    assert(out.includes('<strong>Device 0x4444</strong>'));
    assert(out.includes('<strong>This speaker</strong>'));
    // Routes and last heard (now - seen + file age).
    const row = name => out.split('<tr').find(r => r.includes(`<strong>${name}</strong>`));
    assert(row('Small Lamp').includes('<td>Direct</td>') && row('Small Lamp').includes('Just now'));
    assert(row('&lt;script&gt;x&lt;/script&gt;').includes('<td>Small Lamp</td>'), 'route names the relay');
    assert(row('&lt;b&gt;Hall&lt;/b&gt;').includes('Through &lt;script&gt;'), 'child of plug per neighbour table');
    assert(row('&lt;b&gt;Hall&lt;/b&gt;').includes('10 min ago'));
    assert(row('Device 0x3333').includes('Not heard directly'));
    assert(!/ago|Just now/.test(row('This speaker')), 'the speaker has no "last heard"');
    assert(row('Device 0x6666').includes('Left the network') && row('Device 0x6666').includes('zb-left'));
    assert(row('Small Lamp').includes('zb-quality good">255') && row('&lt;b&gt;Hall&lt;/b&gt;').includes('zb-quality poor">60'));
    // Only devices with an IEEE address can be named; the speaker cannot.
    assert(row('Small Lamp').includes('data-ieee="00:1e:5e:09:02:31:f4:e4"'));
    assert(!row('Device 0x4444').includes('zb-rename') && !row('This speaker').includes('zb-rename'));
    // The table lists routers before end devices, the speaker first.
    const order = ['This speaker', 'Small Lamp', 'Device 0x6666'].map(n => out.indexOf(`<strong>${n}</strong>`));
    assert(order[0] < order[1] && order[1] < order[2]);

    /* Layout: every node placed, inside the drawing, the loop broken onto
     * the speaker, relays nearer the centre than what hangs off them. */
    const page2 = fs.readFileSync('src/adapter/targets/lidar/web/js/target.js', 'utf8');
    assert(!/<style|style=|\.style\./.test(page2), 'the map must not use inline styles');
    const nodes = [...out.matchAll(/<g class="zb-node ([a-z_ ]+)" transform="translate\((-?[\d.]+) (-?[\d.]+)\)">/g)];
    assert.strictEqual(nodes.length, 8);
    const at = {};
    for (const m of nodes) {
        const title = out.slice(m.index).match(/<title>([^<]*)<\/title>/)[1];
        const nwk = title.match(/0x[0-9a-f]{4}/)[0];
        at[nwk] = { x: Number(m[2]), y: Number(m[3]), cls: m[1] };
        assert(Math.hypot(at[nwk].x, at[nwk].y) <= 150.2, `${nwk} inside the map`);
    }
    const r = n => Math.hypot(at[n].x, at[n].y);
    assert.strictEqual(r('0x0000'), 0);
    assert(r('0x9772') < r('0x1111') && r('0x1111') < r('0x2222'), 'one ring per hop');
    assert(Math.abs(r('0x4444') - r('0x9772')) < 0.1 || Math.abs(r('0x5555') - r('0x9772')) < 0.1,
        'a parent loop is broken onto the speaker');
    assert(at['0x6666'].cls.includes('stale') && at['0x3333'].cls.includes('stale'));
    assert(!at['0x9772'].cls.includes('stale') && !at['0x0000'].cls.includes('stale'));
    // Tree edges by quality: lamp direct (255) good, sensor under plug (150) fair.
    assert((out.match(/<line class="zb-link /g) || []).length === 7);
    assert(/<line class="zb-link good"/.test(out) && /<line class="zb-link fair"/.test(out));
    // Names sit away from the speaker so the link to the parent cannot cross
    // them; the speaker itself is named by the legend.
    const label = nwk => { const g = out.split('<g class="zb-node ').find(s => s.includes(`· ${nwk}`));
        const m = g.match(/<text y="(-?\d+)"/); return m && Number(m[1]); };
    assert.strictEqual(label('0x0000'), null);
    for (const nwk of ['0x9772', '0x1111', '0x2222', '0x4444', '0x5555']) {
        assert(label(nwk) !== null, nwk);
        assert(at[nwk].y < 0 ? label(nwk) < 0 : label(nwk) > 0, `${nwk} label on the outer side`);
    }
    assert(out.includes('<i class="zb-dot coordinator"></i>This speaker') &&
        out.includes('<i class="zb-dot unknown"></i>Type not known yet'));
    assert(out.includes('<th><span class="sr-only">Name</span></th>'));
    // The plug-lamp sibling link is the tree edge, so it is not drawn twice.
    assert.strictEqual((out.match(/<line class="zb-mesh /g) || []).length, 0);

    /* Large networks drop the on-map names but keep the tooltips. */
    const many = { format: 1, now: 10, ezsp: 7, frames: 1, links: [],
        nodes: [{ nwk: '0x0000', type: 'coordinator', seen: 0, left: false, ieee: null }].concat(
            Array.from({ length: 60 }, (_, i) => ({ nwk: `0x${(i + 1).toString(16).padStart(4, '0')}`,
                ieee: null, type: i % 3 ? 'end_device' : 'router', seen: 9, left: false, lqi: 200, rssi: -40, route: [] }))) };
    out = await show(zigbeeHub, { map: many, map_age: 0, labels: {} });
    assert(!/<text /.test(out) && (out.match(/<title>/g) || []).length === 61);

    /* CSS for every class the map uses. */
    for (const cls of ['.zb-map{', '.zb-link.good', '.zb-mesh', '.zb-node.router circle', '.zb-node.stale circle',
        '.zb-table{', '.zb-legend{', '.zb-quality.poor', '.light .zb-ring', '.zb-dot.coordinator', '.zb-node.unknown circle', '.zb-dot.unknown']) assert(css.includes(cls), cls);
    console.log('target pages: Lidar Zigbee network map, names, routes and escaping: ok');

    /* Live refresh redraws only the map: a half-edited Mode form survives,
     * and leaving the page stops the timer. */
    globalThis.__timers.length = 0;
    out = await show(zigbeeHub, { map, map_age: 0, labels: {} });
    assert.strictEqual(globalThis.__timers.length, 1);
    assert.strictEqual(globalThis.__timers[0][1], 15000);
    globalThis.__box = { innerHTML: 'old' };
    const query = document.querySelector;
    document.querySelector = sel => (sel === '#zb-network' ? globalThis.__box : query.call(document, sel));
    globalThis.__network = { map, map_age: 0, labels: { 'aa:aa:aa:aa:aa:aa:aa:aa': 'Kitchen plug' } };
    const before = content.innerHTML;
    await globalThis.__timers[0][0]();
    assert(globalThis.__box.innerHTML.includes('<strong>Kitchen plug</strong>'), 'map redrawn with the new name');
    assert.strictEqual(content.innerHTML, before, 'the rest of the page is untouched');
    assert.strictEqual(globalThis.__timers.length, 2, 'next refresh scheduled');
    state.page = 'Overview';
    globalThis.__box.innerHTML = 'kept';
    await globalThis.__timers[1][0]();
    assert.strictEqual(globalThis.__box.innerHTML, 'kept');
    assert.strictEqual(globalThis.__timers.length, 2, 'no refresh after leaving the page');
    console.log('target pages: Lidar Zigbee map live refresh: ok');
})().catch(e => { console.error(e); process.exit(1); });
