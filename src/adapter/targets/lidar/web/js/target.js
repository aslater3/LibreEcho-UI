/* Smart Home Hub: Echo Plus (2nd generation) only.  This file replaces the
 * shared, empty web/js/target.js in the Lidar image, so no other product shows
 * the page.  It drives /api/v1/radio (src/adapter/targets/lidar/api_radio.c).
 *
 * The EFR32 radio runs one firmware at a time.  Changing the mode can rewrite
 * that firmware, which the chip cannot hand back, so the device backs up its
 * stock Zigbee firmware first and this page lets the owner keep a copy.
 * Nothing here talks to the radio: the mode is saved and applied by the
 * device's hub service when the device next starts.
 *
 * In Zigbee mode the page also draws the network the bridge has seen
 * (/api/v1/radio/zigbee-map).  The bridge only reads the radio's replies to
 * Home Assistant, so the map fills in as devices talk and fills out further
 * whenever ZHA scans its routers' neighbour tables.  The radio knows
 * addresses, not names: the owner can name a device here. */
(function () {
  'use strict';

  const MODES = {
    off: {
      label: 'Off',
      detail: 'The radio is left exactly as it is. Nothing is flashed.'
    },
    zigbee: {
      label: 'Zigbee',
      detail: 'A Zigbee coordinator on your network, for Zigbee2MQTT or Home Assistant (ZHA). ' +
        'Uses your uploaded Zigbee firmware, or the stock firmware when none is uploaded.'
    },
    thread: {
      label: 'Thread',
      detail: 'A Thread border router (OpenThread), for Matter-over-Thread devices. ' +
        'Needs OpenThread RCP firmware uploaded below.'
    }
  };
  const STATES = {
    off: 'Off', starting: 'Starting', flashing: 'Writing firmware',
    running: 'Running', error: 'Needs attention'
  };
  const FIRMWARE = {
    'zigbee-ncp': 'Zigbee (EmberZNet NCP)', 'openthread-rcp': 'Thread (OpenThread RCP)',
    bootloader: 'Bootloader only (no application)', unknown: 'Not recognised',
    untouched: 'Not checked (hub off)'
  };
  const NODE_TYPES = {
    coordinator: 'Coordinator', router: 'Router', end_device: 'End device', unknown: 'Not known yet'
  };
  /* Zigbee LQI is 0-255; these match how ZHA colours its own map. */
  const LQI_GOOD = 180, LQI_FAIR = 100;
  const MAP_REFRESH_MS = 15000;
  const MAP_RADIUS = 150;
  /* EB 17 A6 03: the Gecko bootloader image header tag, little-endian. */
  const GBL_MAGIC = [0xEB, 0x17, 0xA6, 0x03];

  function addIcon() {
    const sprite = document.querySelector('.sprite');
    if (!sprite || document.getElementById('hub')) return;
    sprite.insertAdjacentHTML('beforeend',
      '<symbol id="hub" viewBox="0 0 24 24"><circle cx="12" cy="12" r="2.5"/>' +
      '<path d="M8 8a5.7 5.7 0 0 0 0 8M16 8a5.7 5.7 0 0 1 0 8M5 5a10 10 0 0 0 0 14M19 5a10 10 0 0 1 0 14"/></symbol>');
  }

  function bytes(n) {
    return n >= 1024 ? `${(n / 1024).toFixed(1)} KiB` : `${n} bytes`;
  }

  function shortHash(h) {
    return h ? `${h.slice(0, 12)}…` : '';
  }

  function statusPanel(hub) {
    const s = hub.status;
    if (!s) {
      return panel('Status', '<p class="muted">The hub service has not reported yet. It starts with the device; ' +
        'if this stays empty after a restart, this image does not include it.</p>');
    }
    const pending = s.mode && s.mode !== hub.radio;
    const rows = [
      ['Running mode', MODES[s.mode] ? MODES[s.mode].label : s.mode || '—'],
      ['State', STATES[s.state] || s.state || '—'],
      ['Radio firmware', FIRMWARE[s.firmware] || s.firmware || '—']
    ];
    if (s.mode === 'zigbee' && s.bridge_port) {
      rows.push(['Zigbee address', `socket://${location.hostname}:${s.bridge_port}`]);
    }
    const facts = rows.map(([k, v]) => `<dt>${esc(k)}</dt><dd>${esc(v)}</dd>`).join('');
    return panel('Status',
      `<div class="status-line"><span class="status-dot ${s.state === 'running' || s.state === 'off' ? 'ok' : ''}"></span>` +
      `<div><strong>${esc(STATES[s.state] || s.state || 'Unknown')}</strong>` +
      `<small>${esc(s.message || '')}</small></div></div>` +
      `<dl class="facts">${facts}</dl>` +
      (pending ? `<p class="muted"><strong>Restart to apply:</strong> the saved mode is ${esc(MODES[hub.radio].label)}.</p>` : ''));
  }

  function modePanel(hub) {
    const stock = hub.firmware.stock.present;
    const thread = hub.firmware.thread.present;
    const blocked = {
      off: '',
      zigbee: stock ? '' : 'Waiting for the stock firmware backup.',
      thread: !stock ? 'Waiting for the stock firmware backup.' : thread ? '' : 'Upload Thread firmware first.'
    };
    const choices = Object.keys(MODES).map(m =>
      `<label class="switch-row hub-mode"><span><strong>${MODES[m].label}</strong>` +
      `<small class="muted">${esc(blocked[m] || MODES[m].detail)}</small></span>` +
      `<input type="radio" name="hub-mode" value="${m}" ${m === hub.radio ? 'checked' : ''} ${blocked[m] && m !== hub.radio ? 'disabled' : ''}></label>`
    ).join('');
    return panel('Mode', choices +
      `<div id="hub-port-row" ${hub.radio === 'zigbee' ? '' : 'hidden'}>` +
      field('Zigbee network port', String(hub.zigbee_port), 'hub-port', 'number', 'min="1024" max="65535"') +
      `<p class="muted">Address: <code>socket://${esc(location.hostname)}:${hub.zigbee_port}</code>. ` +
      'In Home Assistant add ZHA, choose radio type EZSP and enter that address. ' +
      'Zigbee2MQTT (adapter <code>ember</code>, port <code>tcp://…</code>) needs EmberZNet 7.4 or newer, ' +
      'which the stock firmware is probably too old for; upload your own Zigbee firmware for it.</p></div>' +
      '<p class="muted">The radio holds one firmware at a time. Changing mode can rewrite it; this happens when the device restarts.</p>' +
      `<div class="button-row">${action('Save', 'hub-save')}${action('Save and restart', 'hub-save-restart', 'primary-btn')}</div>`);
  }

  function firmwareRow(title, item, slot, note) {
    const facts = item.present
      ? `<small>${bytes(item.size)} · SHA-256 <code title="${esc(item.sha256)}">${esc(shortHash(item.sha256))}</code></small>`
      : '<small>None</small>';
    const buttons = slot === 'stock'
      ? (item.present ? action('Download', 'hub-download-stock') : '')
      : action(item.present ? 'Replace' : 'Upload', `hub-upload-${slot}`) +
        (item.present ? action('Remove', `hub-remove-${slot}`, 'danger-btn') : '') +
        `<input type="file" id="hub-file-${slot}" accept=".gbl" hidden>`;
    return `<div class="hub-firmware"><div><strong>${esc(title)}</strong>${facts}` +
      `<p class="muted">${note}</p></div><div class="button-row">${buttons}</div></div>`;
  }

  function firmwarePanel(hub) {
    const f = hub.firmware;
    return panel('Firmware',
      firmwareRow('Stock Zigbee backup', f.stock, 'stock', f.stock.present
        ? 'Amazon\'s original radio firmware, copied from this device. Keep a copy: it is the way back to stock.'
        : 'Made automatically by the device the next time it starts. Mode changes are locked until it exists.') +
      firmwareRow('Zigbee firmware', f.zigbee, 'zigbee',
        'Optional. An EmberZNet NCP image (.gbl) for this radio; without one, Zigbee mode uses the stock backup.') +
      firmwareRow('Thread firmware', f.thread, 'thread',
        'An OpenThread RCP image (.gbl) built for this radio, 115200 baud, no hardware flow control.') +
      '<p class="muted hub-note">LibreEcho does not include radio firmware. Files must be unencrypted Gecko bootloader images (.gbl); ' +
      'the device checks each one before it is used.</p>', 'wide');
  }

  /* ---- Zigbee network map ------------------------------------------- */

  function quality(lqi) {
    if (typeof lqi !== 'number' || lqi < 0) return 'unknown';
    return lqi >= LQI_GOOD ? 'good' : lqi >= LQI_FAIR ? 'fair' : 'poor';
  }

  function nodeName(node, labels) {
    if (node.type === 'coordinator') return 'This speaker';
    if (node.ieee && labels[node.ieee]) return labels[node.ieee];
    const made = [node.manufacturer, node.model].filter(Boolean).join(' ');
    return made || `Device ${node.nwk}`;
  }

  /* Seconds since the bridge last heard a node, or null if only a
   * neighbour table has mentioned it. */
  function silence(data, node) {
    if (!node.seen) return null;
    return Math.max(0, data.map.now - node.seen) + Math.max(0, data.map_age || 0);
  }

  function ago(seconds) {
    if (seconds === null) return 'Not heard directly';
    if (seconds < 60) return 'Just now';
    if (seconds < 3600) return `${Math.floor(seconds / 60)} min ago`;
    if (seconds < 86400) return `${Math.floor(seconds / 3600)} h ago`;
    return `${Math.floor(seconds / 86400)} d ago`;
  }

  /* Each node hangs from the device it reaches the speaker through: the
   * first relay of its route record, else its parent in a neighbour table,
   * else the speaker itself.  Loops and unknown parents fall back to the
   * speaker so the drawing is always a tree. */
  function networkTree(map) {
    const byNwk = new Map(map.nodes.map(n => [n.nwk, n]));
    const parent = new Map();
    for (const n of map.nodes) {
      if (n.type === 'coordinator') continue;
      if (Array.isArray(n.route)) parent.set(n.nwk, n.route.length ? n.route[0] : '0x0000');
    }
    for (const l of map.links) {
      if (l.relation === 1 && !parent.has(l.to)) parent.set(l.to, l.from);
      if (l.relation === 0 && !parent.has(l.from)) parent.set(l.from, l.to);
    }
    const root = map.nodes.find(n => n.type === 'coordinator') || { nwk: '0x0000', type: 'coordinator' };
    const children = new Map(map.nodes.map(n => [n.nwk, []]));
    children.set(root.nwk, children.get(root.nwk) || []);
    for (const n of map.nodes) {
      if (n === root) continue;
      let p = parent.get(n.nwk);
      const seen = new Set([n.nwk]);
      for (let at = p; at && at !== root.nwk; at = parent.get(at)) {
        if (seen.has(at) || !byNwk.has(at) || seen.size > 12) { p = root.nwk; break; }
        seen.add(at);
      }
      if (!p || !byNwk.has(p) || p === n.nwk) p = root.nwk;
      parent.set(n.nwk, p);
      children.get(p).push(n);
    }
    return { root, parent, children, byNwk };
  }

  /* A radial tree: the speaker in the middle, each ring one hop further out,
   * every subtree given an arc in proportion to its size. */
  function networkLayout(map) {
    const tree = networkTree(map);
    const order = n => (n.type === 'router' ? 0 : 1);
    const weight = new Map();
    const depthOf = new Map();
    const measure = (n, depth) => {
      depthOf.set(n.nwk, depth);
      const kids = tree.children.get(n.nwk).sort((a, b) => order(a) - order(b) || a.nwk.localeCompare(b.nwk));
      const w = kids.reduce((sum, k) => sum + measure(k, depth + 1), 0);
      weight.set(n.nwk, Math.max(1, w));
      return Math.max(1, w);
    };
    measure(tree.root, 0);
    const deepest = Math.max(1, ...depthOf.values());
    const step = MAP_RADIUS / deepest;
    const place = new Map();
    const assign = (n, start, end) => {
      const depth = depthOf.get(n.nwk);
      const angle = (start + end) / 2;
      place.set(n.nwk, depth ? { x: Math.cos(angle) * depth * step, y: Math.sin(angle) * depth * step } : { x: 0, y: 0 });
      let at = start;
      for (const k of tree.children.get(n.nwk)) {
        const span = (end - start) * weight.get(k.nwk) / weight.get(n.nwk);
        assign(k, at, at + span);
        at += span;
      }
    };
    assign(tree.root, -Math.PI / 2, Math.PI * 1.5);
    return { tree, place, rings: deepest, step };
  }

  function linkQuality(map, a, b) {
    let best = -1;
    for (const l of map.links) {
      if ((l.from === a && l.to === b) || (l.from === b && l.to === a)) best = Math.max(best, l.lqi ?? -1);
    }
    return best;
  }

  function networkSvg(data, layout) {
    const { map, labels } = data;
    const { tree, place } = layout;
    const xy = nwk => place.get(nwk);
    const parts = [];
    for (let r = 1; r <= layout.rings; r++) {
      parts.push(`<circle class="zb-ring" r="${(r * layout.step).toFixed(1)}"></circle>`);
    }
    /* Neighbour-table links that are not the tree edge: thin and dashed. */
    const drawn = new Set();
    for (const l of map.links) {
      const key = [l.from, l.to].sort().join('-');
      if (drawn.has(key) || !place.has(l.from) || !place.has(l.to)) continue;
      drawn.add(key);
      if (tree.parent.get(l.to) === l.from || tree.parent.get(l.from) === l.to) continue;
      const a = xy(l.from), b = xy(l.to);
      parts.push(`<line class="zb-mesh ${quality(linkQuality(map, l.from, l.to))}" x1="${a.x.toFixed(1)}" y1="${a.y.toFixed(1)}" x2="${b.x.toFixed(1)}" y2="${b.y.toFixed(1)}"></line>`);
    }
    for (const n of map.nodes) {
      const p = tree.parent.get(n.nwk);
      if (!p || n === tree.root) continue;
      const a = xy(p), b = xy(n.nwk);
      const lqi = p === tree.root.nwk && Array.isArray(n.route) && !n.route.length ? n.lqi : linkQuality(map, p, n.nwk);
      parts.push(`<line class="zb-link ${quality(lqi)}" x1="${a.x.toFixed(1)}" y1="${a.y.toFixed(1)}" x2="${b.x.toFixed(1)}" y2="${b.y.toFixed(1)}"></line>`);
    }
    const showNames = map.nodes.length <= 40;
    for (const n of map.nodes) {
      const at = xy(n.nwk);
      const name = nodeName(n, labels);
      const quiet = silence(data, n);
      const stale = n.type !== 'coordinator' && (n.left || quiet === null || quiet > 86400) ? ' stale' : '';
      const r = n.type === 'coordinator' ? 11 : n.type === 'router' ? 7 : 5;
      const tip = `${name} · ${NODE_TYPES[n.type] || n.type} · ${n.nwk}${n.left ? ' · left the network' : ''} · ${ago(quiet)}`;
      /* Names go on the side away from the speaker, where the link to the
       * parent (always nearer the centre) cannot run through them.  The
       * speaker has links on every side, so the legend names it instead. */
      const label = showNames && n.type !== 'coordinator'
        ? `<text y="${at.y < 0 ? -(r + 5) : r + 11}">${esc(name.length > 18 ? `${name.slice(0, 17)}…` : name)}</text>` : '';
      parts.push(`<g class="zb-node ${esc(n.type)}${stale}" transform="translate(${at.x.toFixed(1)} ${at.y.toFixed(1)})">` +
        `<title>${esc(tip)}</title><circle r="${r}"></circle>${label}</g>`);
    }
    const box = MAP_RADIUS + 40;
    return `<svg class="zb-map" viewBox="${-box} ${-box} ${box * 2} ${box * 2}" role="img" ` +
      `aria-label="Zigbee network map, ${map.nodes.length} devices">${parts.join('')}</svg>`;
  }

  function networkTable(data) {
    const { map, labels } = data;
    const tree = networkTree(map);
    const rank = { coordinator: 0, router: 1, end_device: 2, unknown: 3 };
    const nodes = [...map.nodes].sort((a, b) => (rank[a.type] ?? 4) - (rank[b.type] ?? 4) ||
      nodeName(a, labels).localeCompare(nodeName(b, labels)));
    const via = n => {
      if (n.type === 'coordinator') return '—';
      if (!Array.isArray(n.route)) {
        const p = tree.parent.get(n.nwk);
        return p && p !== tree.root.nwk ? `Through ${nodeName(tree.byNwk.get(p), labels)}` : 'Not known yet';
      }
      if (!n.route.length) return 'Direct';
      return n.route.map(r => (tree.byNwk.has(r) ? nodeName(tree.byNwk.get(r), labels) : r)).join(' → ');
    };
    const rows = nodes.map(n => {
      const quiet = silence(data, n);
      const signal = typeof n.lqi === 'number'
        ? `<span class="zb-quality ${quality(n.lqi)}">${n.lqi}</span><small>${n.rssi} dBm</small>`
        : '<small>—</small>';
      const name = nodeName(n, labels);
      const rename = n.ieee && n.type !== 'coordinator'
        ? `<button class="secondary-btn zb-rename" data-ieee="${esc(n.ieee)}" data-name="${esc(labels[n.ieee] || '')}">Name</button>` : '';
      return `<tr class="${n.left ? 'zb-left' : ''}"><td><strong>${esc(name)}</strong>` +
        `<small>${esc(n.ieee || 'IEEE address not seen yet')}</small></td>` +
        `<td>${esc(NODE_TYPES[n.type] || n.type)}<small>${esc(n.nwk)}</small></td>` +
        `<td>${signal}</td><td>${esc(via(n))}</td>` +
        `<td>${esc(n.type === 'coordinator' ? '—' : n.left ? 'Left the network' : ago(quiet))}</td><td>${rename}</td></tr>`;
    }).join('');
    return '<div class="zb-table-wrap"><table class="zb-table"><thead><tr><th>Device</th><th>Type</th>' +
      '<th>Signal (LQI)</th><th>Route to the speaker</th><th>Last heard</th><th><span class="sr-only">Name</span></th></tr></thead>' +
      `<tbody>${rows}</tbody></table></div>`;
  }

  function networkBody(data) {
    if (!data.map) {
      return '<p class="muted">Waiting for the Zigbee bridge to report. The map appears a few seconds after it starts.</p>';
    }
    const map = data.map;
    const devices = map.nodes.filter(n => n.type !== 'coordinator');
    const stack = map.stack ? `EmberZNet ${esc(map.stack)}, EZSP ${map.ezsp}` : 'Radio firmware not reported yet';
    const head = `<p class="muted">${devices.length} device${devices.length === 1 ? '' : 's'} seen · ${stack}. ` +
      'Built from the traffic this speaker relays to Home Assistant since the bridge started; ' +
      'devices appear when they next talk. To fill in the links between devices now, open ZHA in Home Assistant, ' +
      'go to Visualisation and choose Refresh topology.</p>';
    if (!devices.length) {
      return head + '<p class="empty-state">No devices heard yet.</p>';
    }
    const legend = '<div class="zb-legend"><span><i class="zb-key good"></i>Strong</span>' +
      '<span><i class="zb-key fair"></i>Fair</span><span><i class="zb-key poor"></i>Weak</span>' +
      '<span><i class="zb-key unknown"></i>Not measured</span>' +
      '<span><i class="zb-dot coordinator"></i>This speaker</span>' +
      '<span><i class="zb-dot router"></i>Router</span><span><i class="zb-dot end_device"></i>End device</span>' +
      '<span><i class="zb-dot unknown"></i>Type not known yet</span>' +
      '<span><i class="zb-dot stale"></i>Quiet for a day, or left</span></div>';
    return head + networkSvg(data, networkLayout(map)) + legend + networkTable(data) +
      `<div class="button-row">${action('Refresh', 'zb-refresh')}</div>`;
  }

  function networkPanel(data) {
    return panel('Zigbee network', `<div id="zb-network">${networkBody(data)}</div>`, 'wide');
  }

  function bindNetwork(hub) {
    const refresh = $('#zb-refresh');
    if (refresh) refresh.onclick = () => refreshNetwork(hub, true);
    $$('.zb-rename').forEach(button => {
      button.onclick = async () => {
        const name = prompt(`Name for ${button.dataset.ieee} (up to 32 characters; empty to clear)`, button.dataset.name);
        if (name === null) return;
        try {
          await api('/radio/zigbee-labels', {
            method: 'PUT', body: JSON.stringify({ ieee: button.dataset.ieee, label: name.trim() })
          });
          toast(name.trim() ? 'Name saved' : 'Name cleared');
        } catch (e) {
          toast(e.message, true);
        }
        await refreshNetwork(hub, false);
      };
    });
  }

  /* Redraw only the map, so a half-edited Mode form is never reset. */
  async function refreshNetwork(hub, manual) {
    const generation = state.renderGeneration;
    clearTimeout(state.timer);
    try {
      const data = await api('/radio/zigbee-map');
      if (generation !== state.renderGeneration || state.page !== 'Smart Home Hub') return;
      const box = $('#zb-network');
      if (box && !state.busy) {
        box.innerHTML = networkBody(data);
        bindNetwork(hub);
      }
    } catch (e) {
      if (manual) toast(e.message, true);
    }
    if (generation === state.renderGeneration && state.page === 'Smart Home Hub') {
      state.timer = setTimeout(() => refreshNetwork(hub, false), MAP_REFRESH_MS);
    }
  }

  function toBase64(view) {
    let text = '';
    for (let i = 0; i < view.length; i += 0x8000) {
      text += String.fromCharCode.apply(null, view.subarray(i, i + 0x8000));
    }
    return btoa(text);
  }

  async function upload(hub, slot, file, button) {
    if (!file) return;
    if (file.size > hub.max_firmware_bytes) {
      toast(`That file is larger than ${bytes(hub.max_firmware_bytes)}`, true);
      return;
    }
    const data = new Uint8Array(await file.arrayBuffer());
    if (data.length < 12 || GBL_MAGIC.some((b, i) => data[i] !== b)) {
      toast('That is not a Gecko bootloader image (.gbl)', true);
      return;
    }
    const step = hub.chunk_bytes;
    const label = button.textContent;
    setBusy(true);
    try {
      for (let offset = 0; offset < data.length; offset += step) {
        button.textContent = `Uploading ${Math.floor(offset * 100 / data.length)}%`;
        await api(`/radio/firmware/${slot}`, {
          method: 'POST',
          body: JSON.stringify({ offset, data: toBase64(data.subarray(offset, offset + step)) })
        });
      }
      button.textContent = 'Checking…';
      await api(`/radio/firmware/${slot}/commit`, { method: 'POST', body: '{}' });
      toast(`${slot === 'thread' ? 'Thread' : 'Zigbee'} firmware stored`);
    } catch (e) {
      toast(e.message, true);
    } finally {
      button.textContent = label;
      setBusy(false);
      await render();
    }
  }

  async function downloadStock(hub, button) {
    const label = button.textContent;
    const parts = [];
    let offset = 0, size = hub.firmware.stock.size;
    setBusy(true);
    try {
      while (offset < size) {
        button.textContent = `Downloading ${Math.floor(offset * 100 / size)}%`;
        const chunk = await api(`/radio/firmware/stock/${offset}`);
        const text = atob(chunk.data);
        const part = new Uint8Array(text.length);
        for (let i = 0; i < text.length; i++) part[i] = text.charCodeAt(i);
        if (!part.length) throw new Error('The download stopped early');
        parts.push(part);
        offset += part.length;
        size = chunk.size;
      }
      const url = URL.createObjectURL(new Blob(parts, { type: 'application/octet-stream' }));
      const link = document.createElement('a');
      link.href = url;
      link.download = `echo-plus-stock-zigbee-${hub.firmware.stock.sha256.slice(0, 8)}.gbl`;
      document.body.appendChild(link);
      link.click();
      link.remove();
      setTimeout(() => URL.revokeObjectURL(url), 10000);
    } catch (e) {
      toast(e.message, true);
    } finally {
      button.textContent = label;
      setBusy(false);
    }
  }

  async function save(hub, restart) {
    const mode = (document.querySelector('input[name="hub-mode"]:checked') || {}).value || hub.radio;
    const body = { radio: mode };
    if (mode === 'zigbee') {
      const port = Number($('#hub-port').value);
      if (!Number.isInteger(port) || port < 1024 || port > 65535) {
        toast('The Zigbee port must be from 1024 to 65535', true);
        return;
      }
      body.zigbee_port = port;
    }
    setBusy(true);
    try {
      await api('/radio', { method: 'PUT', body: JSON.stringify(body) });
      toast(`Smart Home Hub set to ${MODES[mode].label}`);
    } catch (e) {
      toast(e.message, true);
      setBusy(false);
      await render();
      return;
    }
    setBusy(false);
    if (restart) {
      await power('reboot', 'Reboot', `Restart now to switch the Smart Home Hub to ${MODES[mode].label}?` +
        (mode === 'off' ? '' : ' The radio firmware may be rewritten during start-up.'));
      return;
    }
    await render();
  }

  function bind(hub) {
    $$('input[name="hub-mode"]').forEach(input => input.addEventListener('change', () => {
      $('#hub-port-row').hidden = input.value !== 'zigbee';
    }));
    $('#hub-save').onclick = () => save(hub, false);
    $('#hub-save-restart').onclick = () => save(hub, true);
    const download = $('#hub-download-stock');
    if (download) download.onclick = () => downloadStock(hub, download);
    ['zigbee', 'thread'].forEach(slot => {
      const button = $(`#hub-upload-${slot}`), input = $(`#hub-file-${slot}`), remove = $(`#hub-remove-${slot}`);
      if (button && input) {
        button.onclick = () => input.click();
        input.onchange = () => upload(hub, slot, input.files[0], button);
      }
      if (remove) {
        remove.onclick = async () => {
          if (!confirm(`Remove the uploaded ${slot === 'thread' ? 'Thread' : 'Zigbee'} firmware from this device?`)) return;
          try {
            await api(`/radio/firmware/${slot}`, { method: 'DELETE' });
            toast('Firmware removed');
          } catch (e) {
            toast(e.message, true);
          }
          await render();
        };
      }
    });
  }

  async function smartHomeHubPage() {
    const generation = state.renderGeneration;
    const hub = await api('/radio');
    const zigbee = hub.status && hub.status.mode === 'zigbee';
    let network = null;
    if (zigbee) {
      try {
        network = await api('/radio/zigbee-map');
      } catch (e) {
        network = { map: null, labels: {} };
      }
    }
    if (generation !== state.renderGeneration || state.page !== 'Smart Home Hub') return;
    content.innerHTML = `<div class="settings-grid">${statusPanel(hub)}${modePanel(hub)}` +
      `${network ? networkPanel(network) : ''}${firmwarePanel(hub)}</div>`;
    bind(hub);
    if (network) {
      bindNetwork(hub);
      state.timer = setTimeout(() => refreshNetwork(hub, false), MAP_REFRESH_MS);
    }
  }

  addIcon();
  globalThis.LIBREECHO_TARGET_PAGES = [{
    name: 'Smart Home Hub',
    icon: 'hub',
    after: 'Bluetooth',
    description: 'Zigbee and Thread from the built-in radio',
    render: smartHomeHubPage
  }];
})();
