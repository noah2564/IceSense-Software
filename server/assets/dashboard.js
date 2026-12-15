/* IceSense dashboard: device tiles, time-synced charts (uPlot) and state changes.
   Data comes from api/series.php. Colours are CSS custom properties (icesense.css),
   read when the charts are built, so a theme change rebuilds them. */
(() => {
    'use strict';

    const root = document.getElementById('dash');
    if (!root || !document.getElementById('charts')) return;   // "no data yet" page

    const $ = (id) => document.getElementById(id);
    const devices = JSON.parse(root.dataset.devices);
    const STATE_NAMES = JSON.parse(root.dataset.states);        // {"0":"unknown", ...}
    const MAX_POINTS = +root.dataset.maxPoints || 1500;
    const RANGES = {
        '1m': 60e3, '5m': 5 * 60e3, '15m': 15 * 60e3, '1h': 3600e3, '3h': 3 * 3600e3, '6h': 6 * 3600e3,
        '24h': 86400e3, '7d': 7 * 86400e3, '30d': 30 * 86400e3,
    };
    const RANGE_KEY = 'icsRange';  // last preset, per browser (the URL hash wins when it has one)
    const TEMP_SERIES = [
        { key: 'temp', label: 'Main PCB', color: '--series-1' },
        { key: 'captemp', label: 'Capacitive', color: '--series-2' },
        { key: 'chip', label: 'SoC', color: '--series-3' },
    ];
    // Resistive board (fw 0.12.0): each pull-up's own reading, drawn over the chosen value (a wide band).
    const RES_SERIES = [
        { key: 'res10k', label: '10k', ohm: 10000, color: '--series-3' },
        { key: 'res100k', label: '100k', ohm: 100000, color: '--series-1' },
        { key: 'res1m', label: '1M', ohm: 1000000, color: '--series-2' },
    ];
    // Timeline lanes below the state band: [series key, colour, label]. Labels must fit the 58 px y axis.
    const OUT_LANES = [['defrost', '--lane-defrost', 'Defrost'], ['heater', '--lane-heater', 'Main htr'],
        ['capheater', '--lane-heater', 'Cap htr'], ['relay', '--lane-heater', 'Relay']];
    const LANES = ['State', ...OUT_LANES.map((x) => x[2])];
    // Energy chart: spans where each heater was on, shaded behind the energy line: [series key, colour, label]
    const ENERGY_BANDS = [['heater', '--series-2', 'Main PCB heater on'], ['capheater', '--series-3', 'Capacitive PCB heater on']];

    let device = devices[0].id;
    let range = { preset: RANGES[localStorage.getItem(RANGE_KEY)] ? localStorage.getItem(RANGE_KEY) : '24h' };
    const rangeStack = [];       // ranges to go back to after a zoom (not "history": that hides window.history)
    let data = null;             // last api/series.php reply
    let charts = null;           // {timeline, thick, cap, res, temp, energy}
    const tempShow = TEMP_SERIES.map(() => true);
    let timer = null;
    let lastZoom = 0;
    let loadSeq = 0;             // only the newest request may render (clicks can overtake each other)

    /* ---------------- helpers ---------------- */

    const css = (name) => getComputedStyle(document.documentElement).getPropertyValue(name).trim();
    const stateColor = (s) => css('--st-' + (s == null ? 0 : s)) || css('--st-0');
    const stateName = (s) => (s == null ? 'no data' : STATE_NAMES[s] || 'state ' + s);
    const num = (v, d) => (v == null || !isFinite(v) ? null : (+v).toFixed(d));
    const pad = (n) => String(n).padStart(2, '0');

    function fmtTime(ms, withDate) {
        const t = new Date(ms);
        const hms = pad(t.getHours()) + ':' + pad(t.getMinutes()) + ':' + pad(t.getSeconds());
        return withDate ? t.toLocaleDateString(undefined, { day: 'numeric', month: 'short' }) + ' ' + hms : hms;
    }
    function fmtDur(ms) {
        const s = Math.round(ms / 1000);
        if (s < 90) return s + ' s';
        const m = Math.round(s / 60);
        if (m < 90) return m + ' min';
        const h = s / 3600;
        return h < 48 ? h.toFixed(1) + ' h' : (h / 24).toFixed(1) + ' days';
    }
    const ago = (ms) => fmtDur(Math.max(0, Date.now() - ms)) + ' ago';
    /** Heater on-time to 0.1 s: "1 h 02 min 03.4 s", "3 min 10.0 s", "12.3 s"; null = no count in the range. */
    function dur(ms) {
        if (ms == null) return 'no data';
        const t = Math.round(ms / 100), h = Math.floor(t / 36000), m = Math.floor((t % 36000) / 600);
        const s = ((t % 600) / 10).toFixed(1);
        return h ? `${h} h ${pad(m)} min ${s.padStart(4, '0')} s` : m ? `${m} min ${s.padStart(4, '0')} s` : `${s} s`;
    }
    /** Energy in Wh -> "0.42 mWh", "12.3 mWh", "1.25 Wh", "3.40 kWh"; null = no data. */
    function fmtEnergy(wh) {
        if (wh == null) return 'no data';
        const [v, u] = wh < 1 ? [wh * 1000, 'mWh'] : wh < 1000 ? [wh, 'Wh'] : [wh / 1000, 'kWh'];
        return v.toFixed(v < 10 ? 2 : v < 100 ? 1 : 0) + ' ' + u;
    }
    /** Resistance in ohm -> "154 Ω", "43.2 kΩ", "12.2 MΩ". */
    function fmtOhm(o) {
        const [v, u] = o >= 1e6 ? [o / 1e6, 'MΩ'] : o >= 1e3 ? [o / 1e3, 'kΩ'] : [o, 'Ω'];
        return v.toPrecision(3) + ' ' + u;
    }
    /** Unit for the energy chart, from the range total: [multiplier from Wh, name]. */
    function energyUnit() {
        const t = data && data.energy_wh && data.energy_wh.total;
        return t == null || t < 1 ? [1000, 'mWh'] : t < 1000 ? [1, 'Wh'] : [1e-3, 'kWh'];
    }
    const toLocalInput = (ms) => {
        const t = new Date(ms);
        return t.getFullYear() + '-' + pad(t.getMonth() + 1) + '-' + pad(t.getDate()) + 'T' + pad(t.getHours()) + ':' + pad(t.getMinutes());
    };

    /** Creates an element with text, never HTML. */
    function el(tag, text, cls) {
        const n = document.createElement(tag);
        if (text != null) n.textContent = text;
        if (cls) n.className = cls;
        return n;
    }

    /* ---------------- range + URL ---------------- */

    function readHash() {
        const p = new URLSearchParams(location.hash.slice(1));
        if (devices.some((d) => d.id === p.get('d'))) device = p.get('d');
        if (RANGES[p.get('r')]) range = { preset: p.get('r') };
        else if (+p.get('from') > 0 && +p.get('to') > +p.get('from')) range = { preset: 'custom', from: +p.get('from'), to: +p.get('to') };
    }
    function writeHash() {
        const p = new URLSearchParams({ d: device });
        if (range.preset === 'custom') { p.set('from', Math.round(range.from)); p.set('to', Math.round(range.to)); }
        else p.set('r', range.preset);
        window.history.replaceState(null, '', '#' + p.toString());
    }
    function currentWindow() {
        if (range.preset === 'custom') return [range.from, range.to];
        const to = Date.now();
        return [to - RANGES[range.preset], to];
    }

    /* ---------------- loading ---------------- */

    async function load() {
        clearTimeout(timer);
        writeHash();
        const [from, to] = currentWindow();
        const width = $('charts').clientWidth || 800;
        const points = Math.min(MAX_POINTS, Math.max(200, Math.round(width * 1.2)));
        const q = new URLSearchParams({ device, from: Math.round(from), to: Math.round(to), points });
        const seq = ++loadSeq;
        try {
            const res = await fetch('api/series.php?' + q, { headers: { Accept: 'application/json' } });
            if (res.status === 401) { location.href = 'index.php'; return; }
            const j = await res.json();
            if (seq !== loadSeq) return;             // a newer request is on its way
            if (!j.ok) throw new Error(j.error || 'request failed');
            data = j;
            $('err').hidden = true;
            render();
        } catch (e) {
            if (seq !== loadSeq) return;
            $('err').textContent = 'Could not load the data: ' + e.message;
            $('err').hidden = false;
        }
        schedule();
    }

    /** Presets that end at "now" refresh while the tab is visible: every 10 s up to 1 h, else every 30 s. */
    const refreshMs = () => (RANGES[range.preset] <= 3600e3 ? 10000 : 30000);
    function schedule() {
        clearTimeout(timer);
        if (range.preset === 'custom') return;
        timer = setTimeout(() => (document.hidden ? schedule() : load()), refreshMs());
    }
    document.addEventListener('visibilitychange', () => {
        if (!document.hidden && range.preset !== 'custom' && data && Date.now() - data.now > refreshMs()) load();
    });

    /* ---------------- render ---------------- */

    function render() {
        renderHead();
        renderCharts();
        renderChanges();
        renderMeta();
        renderControls();
    }

    function renderHead() {
        const d = data.device, l = data.latest;
        const title = $('device-title');
        if (title) title.textContent = d.title;
        $('conn').classList.toggle('online', d.online);
        $('conn-text').textContent = d.online
            ? 'online · last upload ' + ago(d.last_live)
            : d.last_live ? 'offline · last upload ' + ago(d.last_live) : 'only relayed data so far';

        const chip = $('t-state');
        chip.textContent = l ? stateName(l.state) : '–';
        chip.style.setProperty('--chip', stateColor(l ? l.state : null));
        $('t-thick').textContent = l && num(l.thickness_mm, 2) !== null ? num(l.thickness_mm, 2) + ' mm' : '–';
        $('t-defrost').textContent = !l || l.state === 0 || l.defrost_request == null ? '–' : l.defrost_request ? 'yes' : 'no';
        $('t-cap').textContent = l && num(l.cap_delta_pct, 1) !== null ? num(l.cap_delta_pct, 1) + ' %' : '–';
        $('t-res').textContent = l && l.res_log10 != null ? fmtOhm(Math.pow(10, l.res_log10)) : '–';
        const rr = l ? RES_SERIES.find((x) => x.ohm === l.res_pullup_ohm) : null;   // pull-up in use, in its line colour
        const rs = $('t-res-range');
        rs.textContent = rr ? rr.label + ' pull-up' : '';
        rs.style.color = rr ? css(rr.color) : '';
        $('t-temp').textContent = l && num(l.temp_c, 1) !== null ? num(l.temp_c, 1) + ' °C' : '–';
        $('t-captemp').textContent = l && num(l.cap_temp_c, 1) !== null ? num(l.cap_temp_c, 1) + ' °C' : '–';
        $('t-chip').textContent = l && num(l.chip_temp_c, 1) !== null ? num(l.chip_temp_c, 1) + ' °C' : '–';
        const onOff = (v, on = 'on', off = 'off') => (!l || v == null ? '–' : v ? on : off);
        $('t-heater').textContent = onOff(l && l.heater_on);
        $('t-capheater').textContent = onOff(l && l.cap_heater_on);
        $('t-relay').textContent = onOff(l && l.relay_on, 'closed', 'open');
        const en = data.energy_wh || {};
        $('t-energy').textContent = en.total == null ? '–' : fmtEnergy(en.total);
        renderEnergyText();

        const meta = [];
        if (l) meta.push('Newest reading ' + fmtTime(l.ts, Date.now() - l.ts > 86400e3) + ' (' + ago(l.ts) + ')');
        if (d.fw) meta.push('firmware ' + d.fw);
        if (d.rssi != null) meta.push('Wi-Fi ' + d.rssi + ' dBm');
        meta.push(d.id);
        $('t-meta').textContent = meta.join(' · ');
    }

    /** Under the energy chart: on-time and energy per heater in the range, and the power each was counted with. */
    function renderEnergyText() {
        const ot = data.on_time || {}, en = data.energy_wh || {}, l = data.latest || {};
        $('energy-unit').textContent = energyUnit()[1] + ', both heaters, from the start of the range';
        const part = (name, ms, wh, w) => ms == null ? null :
            name + ' on ' + dur(ms) + (wh == null ? ' (no power sent: firmware before 0.11.0?)' : ' = ' + fmtEnergy(wh) + (w != null ? ' at ' + w + ' W' : ''));
        const parts = [part('Main PCB heater', ot.heater, en.heater, l.heater_power_w),
            part('capacitive PCB heater', ot.cap_heater, en.cap_heater, l.cap_heater_power_w)].filter((x) => x);
        $('energy-total').textContent = !parts.length
            ? 'No heater on-time in this range (no heater fitted, or firmware before 0.11.0).'
            : 'In this range: ' + parts.join(' · ') + (en.total != null ? ' · total ' + fmtEnergy(en.total) : '')
              + '. Energy = exact on-time × heater power.';
    }

    function renderMeta() {
        const s = data.series;
        const real = s.t.length - s.gaps.length;
        $('empty').hidden = s.rows > 0;
        $('chart-meta').textContent = s.rows === 0 ? '' : s.rows.toLocaleString() + ' readings · '
            + (s.rows <= real ? 'every reading shown' : 'each point averages ' + fmtDur(s.bucket_ms))
            + (s.gaps.length ? ' · ' + s.gaps.length + ' gap' + (s.gaps.length > 1 ? 's' : '') + ' without data' : '');
        const [from, to] = [data.from, data.to];
        $('export').href = 'export.php?' + new URLSearchParams({ device, from, to });
    }

    function renderControls() {
        document.querySelectorAll('#ranges button').forEach((b) =>
            b.classList.toggle('active', b.dataset.range === range.preset));
        $('back').hidden = rangeStack.length === 0;
    }

    /* ---------------- charts ---------------- */

    function seriesData() {
        const s = data.series;
        return {
            timeline: [s.t, s.t.map(() => null)],
            thick: [s.t, s.thickness],
            cap: [s.t, s.cap],
            res: [s.t, s.res, ...RES_SERIES.map((x) => s[x.key] || s.t.map(() => null))],
            temp: [s.t, ...TEMP_SERIES.map((x) => s[x.key])],
            energy: [s.t, s.energy.map((v) => (v == null ? null : v * energyUnit()[0]))],
        };
    }

    function chartWidth() {
        return Math.max(260, $('c-thick').clientWidth || $('charts').clientWidth);
    }

    function baseOpts(height, extra = {}) {
        const ink = css('--muted'), grid = css('--line');
        const font = '12px system-ui, -apple-system, "Segoe UI", sans-serif';
        return Object.assign({
            width: chartWidth(),
            height,
            legend: { show: false },
            cursor: {
                sync: { key: 'icesense', setSeries: false },
                drag: { x: true, y: false, setScale: false },
                points: { size: 7 },
            },
            scales: { x: { time: true, range: () => [data.from / 1000, data.to / 1000] } },
            axes: [
                { stroke: ink, font, size: 30, values: xTicks, incrs: X_INCRS, space: xSpace,
                  grid: { stroke: grid, width: 1 }, ticks: { stroke: grid, width: 1, size: 4 } },
                { stroke: ink, font, size: 58, grid: { stroke: grid, width: 1 }, ticks: { show: false } },
            ],
            hooks: { setSelect: [onSelect] },
        }, extra);
    }

    /** X tick steps in seconds: uPlot's default jumps from 1 to 5 min, which leaves a 5 min range on a phone one label. */
    const X_INCRS = [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 10800, 21600, 43200,
        86400, 2 * 86400, 7 * 86400, 14 * 86400, 30 * 86400];
    /** Room per label: HH:MM:SS needs more than HH:MM, so short ranges space their ticks wider. */
    const xSpace = (u, ax, min, max) => (max - min <= 1800 ? 80 : 60);

    /** One-line x labels: 24 h clock; the date at midnight or when the ticks are whole days. */
    function xTicks(u, splits, axisIdx, space, incr) {
        return splits.map((sec) => {
            const t = new Date(sec * 1000);
            if (incr >= 86400 || (t.getHours() === 0 && t.getMinutes() === 0)) {
                return t.toLocaleDateString(undefined, { day: 'numeric', month: 'short' });
            }
            const hm = pad(t.getHours()) + ':' + pad(t.getMinutes());
            return incr < 60 ? hm + ':' + pad(t.getSeconds()) : hm;     // seconds only on short ranges
        });
    }

    const line = (label, colorVar, show = true) => ({
        label, show, stroke: css(colorVar), width: 2, spanGaps: false, points: { show: false },
    });

    function buildCharts() {
        if (charts) Object.values(charts).forEach((u) => u.destroy());
        const d = seriesData();
        const make = (id, opts, arr) => {
            const box = $(id);
            box.textContent = '';
            return new uPlot(opts, arr, box);
        };

        charts = {};
        charts.timeline = make('c-timeline', baseOpts(160, {
            series: [{}, { label: 'lanes', stroke: 'transparent', points: { show: false } }],
            scales: { x: { time: true, range: () => [data.from / 1000, data.to / 1000] }, y: { range: [0, 1] } },
            axes: [
                baseOpts(0).axes[0],
                { size: 58, values: () => [], grid: { show: false }, ticks: { show: false } },
            ],
            hooks: { setSelect: [onSelect], draw: [drawLanes] },
        }), d.timeline);

        const thickOpts = baseOpts(170, { series: [{}, line('Ice thickness', '--series-1')] });
        thickOpts.scales.y = { range: (u, min, max) => [0, Math.max(0.5, (max || 0) * 1.1)] };
        thickOpts.hooks.setCursor = [onCursor];
        charts.thick = make('c-thick', thickOpts, d.thick);

        const capOpts = baseOpts(170, { series: [{}, line('Capacitance change', '--series-1')] });
        capOpts.scales.y = { range: (u, min, max) => uPlot.rangeNum(Math.min(0, min ?? 0), Math.max(1, max ?? 1), 0.1, true) };
        charts.cap = make('c-cap', capOpts, d.cap);

        // chosen value: a wide translucent band; the three pull-up ranges: thin solid lines on top
        const band = { ...line('chosen', '--res-band'), width: 9, alpha: 0.35 };
        charts.res = make('c-res', baseOpts(190, {
            series: [{}, band, ...RES_SERIES.map((x) => ({ ...line(x.label, x.color), width: 1.6 }))],
        }), d.res);

        charts.temp = make('c-temp', baseOpts(190, {
            series: [{}, ...TEMP_SERIES.map((x, i) => line(x.label, x.color, tempShow[i]))],
        }), d.temp);

        const energyOpts = baseOpts(190, { series: [{}, line('Heater energy', '--series-1')] });
        energyOpts.scales.y = { range: (u, min, max) => [0, max > 0 ? max * 1.08 : 1] };   // energy is never negative
        energyOpts.hooks.drawClear = [drawEnergyBands];
        charts.energy = make('c-energy', energyOpts, d.energy);

        buildLegends();
    }

    function renderCharts() {
        if (!charts) { buildCharts(); return; }
        const d = seriesData();
        Object.entries(charts).forEach(([k, u]) => u.setData(d[k]));
    }

    /** The timeline: state colour band, defrost request, heater and relay lanes, drawn on the canvas. */
    function drawLanes(u) {
        if (!data) return;
        const ctx = u.ctx, dpr = devicePixelRatio || 1;
        const { left, top, width, height } = u.bbox;
        const gap = 4 * dpr, laneH = (height - (LANES.length - 1) * gap) / LANES.length;
        const X = (ms) => u.valToPos(ms / 1000, 'x', true);
        const laneY = (i) => top + i * (laneH + gap);

        ctx.save();
        ctx.beginPath();
        ctx.rect(left, top, width, height);
        ctx.clip();

        // Lane 0: states, from each change to the next (exact, not averaged).
        const st = data.states, end = data.last_ts ?? data.to;
        for (let i = 0; i < st.length; i++) {
            const a = st[i][0], b = i + 1 < st.length ? st[i + 1][0] : end;
            ctx.fillStyle = stateColor(st[i][1]);
            ctx.fillRect(X(a), laneY(0), Math.max(dpr, X(b) - X(a)), laneH);
        }
        // Lanes 1-4: defrost request, heaters, relay, per bucket (MAX: a short pulse still shows).
        const s = data.series, half = s.bucket_ms / 2;
        OUT_LANES.forEach(([key, color], i) => {
            const lane = i + 1;
            ctx.fillStyle = css(color);
            let start = null, last = null;
            const flush = () => {
                if (start !== null) ctx.fillRect(X(start), laneY(lane), Math.max(dpr, X(last) - X(start)), laneH);
                start = null;
            };
            s.t.forEach((t, i) => {
                const ms = t * 1000;
                if (s[key][i] === 1) {
                    if (start === null) start = ms - half;
                    last = ms + half;
                } else flush();
            });
            flush();
        });
        // No data = no band.
        s.gaps.forEach(([a, b]) => ctx.clearRect(X(a), top, X(b) - X(a), height));
        ctx.restore();

        ctx.fillStyle = css('--muted');
        ctx.font = 12 * dpr + 'px system-ui, -apple-system, "Segoe UI", sans-serif';
        ctx.textAlign = 'right';
        ctx.textBaseline = 'middle';
        LANES.forEach((name, i) => ctx.fillText(name, left - 8 * dpr, laneY(i) + laneH / 2));
    }

    /** Energy chart: shade the buckets where each heater was on (MAX per bucket: a short run still shows). */
    function drawEnergyBands(u) {
        if (!data) return;
        const ctx = u.ctx, dpr = devicePixelRatio || 1;
        const { left, top, width, height } = u.bbox;
        const X = (ms) => u.valToPos(ms / 1000, 'x', true);
        const s = data.series, half = s.bucket_ms / 2;
        ctx.save();
        ctx.beginPath();
        ctx.rect(left, top, width, height);
        ctx.clip();
        ctx.globalAlpha = 0.22;
        ENERGY_BANDS.forEach(([key, color]) => {
            ctx.fillStyle = css(color);
            let start = null, last = null;
            const flush = () => {
                if (start !== null) ctx.fillRect(X(start), top, Math.max(dpr, X(last) - X(start)), height);
                start = null;
            };
            s.t.forEach((t, i) => {
                if (s[key][i] === 1) {
                    if (start === null) start = t * 1000 - half;
                    last = t * 1000 + half;
                } else flush();
            });
            flush();
        });
        ctx.restore();
    }

    function buildLegends() {
        const sl = $('state-legend');
        sl.textContent = '';
        Object.keys(STATE_NAMES).forEach((k) => {
            const item = el('span');
            const sw = el('span', null, 'sw');
            sw.style.setProperty('--sw', stateColor(+k));
            item.append(sw, STATE_NAMES[k]);
            sl.append(item);
        });
        [['Defrost request', '--lane-defrost'], ['Heater on / relay closed', '--lane-heater']].forEach(([label, v]) => {
            const item = el('span');
            const sw = el('span', null, 'sw');
            sw.style.setProperty('--sw', css(v));
            item.append(sw, label);
            sl.append(item);
        });

        const rl = $('res-legend');
        rl.textContent = '';
        [['chosen', '--res-band', 'sw band'], ...RES_SERIES.map((x) => [x.label + ' pull-up', x.color, 'sw line'])]
            .forEach(([label, v, cls]) => {
                const item = el('span');
                const sw = el('span', null, cls);
                sw.style.setProperty('--sw', css(v));
                item.append(sw, label);
                rl.append(item);
            });

        const egl = $('energy-legend');
        egl.textContent = '';
        const eLine = el('span');
        const eSw = el('span', null, 'sw line');
        eSw.style.setProperty('--sw', css('--series-1'));
        eLine.append(eSw, 'Energy used');
        egl.append(eLine);
        ENERGY_BANDS.forEach(([, v, label]) => {
            const item = el('span');
            const sw = el('span', null, 'sw band');
            sw.style.setProperty('--sw', css(v));
            item.append(sw, label);
            egl.append(item);
        });

        const tl = $('temp-legend');
        tl.textContent = '';
        TEMP_SERIES.forEach((x, i) => {
            const b = el('button');
            b.type = 'button';
            b.setAttribute('aria-pressed', String(tempShow[i]));
            b.title = 'Show or hide ' + x.label;
            const sw = el('span', null, 'sw line');
            sw.style.setProperty('--sw', css(x.color));
            b.append(sw, x.label);
            b.addEventListener('click', () => {
                tempShow[i] = !tempShow[i];
                b.setAttribute('aria-pressed', String(tempShow[i]));
                charts.temp.setSeries(i + 1, { show: tempShow[i] });
            });
            tl.append(b);
        });
    }

    /* ---------------- readout (one line for every series at the cursor) ---------------- */

    function stateAt(ms) {
        const st = data.states;
        let lo = 0, hi = st.length - 1, found = null;
        while (lo <= hi) {
            const mid = (lo + hi) >> 1;
            if (st[mid][0] <= ms) { found = st[mid][1]; lo = mid + 1; } else hi = mid - 1;
        }
        return found;
    }

    function onCursor(u) {
        const out = $('readout');
        const i = u.cursor.idx;
        const s = data && data.series;
        if (i == null || !s || s.t[i] == null || s.thickness[i] === null && s.cap[i] === null && s.temp[i] === null) {
            out.textContent = '';
            out.append(el('span', 'Point at a chart to read the values · drag across it to zoom in, double-click to zoom out', 'muted'));
            return;
        }
        const ms = s.t[i] * 1000;
        const parts = [];
        const add = (value, label, colorVar) => {
            const span = el('span');
            if (colorVar) {
                const sw = el('span', null, 'sw');
                sw.style.background = css(colorVar);
                span.append(sw);
            }
            span.append(el('strong', value), ' ' + label);
            parts.push(span);
        };
        const st = stateAt(ms);
        parts.push(el('strong', fmtTime(ms, data.to - data.from > 86400e3)));
        add(stateName(st), 'state', '--st-' + (st ?? 0));
        if (num(s.thickness[i], 2) !== null) add(num(s.thickness[i], 2) + ' mm', 'ice');
        if (num(s.cap[i], 2) !== null) add(num(s.cap[i], 2) + ' %', 'ΔC');
        if (num(s.res[i], 2) !== null) add(num(s.res[i], 2), 'log₁₀ R');
        RES_SERIES.forEach((x) => { const v = s[x.key] ? num(s[x.key][i], 2) : null; if (v !== null) add(v, x.label, x.color); });
        TEMP_SERIES.forEach((x) => { if (num(s[x.key][i], 1) !== null) add(num(s[x.key][i], 1) + ' °C', x.label, x.color); });
        if (s.defrost[i] === 1) add('defrost', 'requested');
        if (s.heater[i] != null) add(s.heater[i] ? 'on' : 'off', 'main PCB heater');
        if (s.capheater[i] != null) add(s.capheater[i] ? 'on' : 'off', 'capacitive PCB heater');
        if (s.relay[i] != null) add(s.relay[i] ? 'closed' : 'open', 'relay');
        if (s.energy[i] != null) add(fmtEnergy(s.energy[i]), 'heater energy since range start');
        out.textContent = '';
        out.append(...parts);
    }

    /* ---------------- zoom by dragging ---------------- */

    function onSelect(u) {
        const w = u.select.width;
        if (w < 8) return;
        const a = u.posToVal(u.select.left, 'x') * 1000;
        const b = u.posToVal(u.select.left + w, 'x') * 1000;
        Object.values(charts).forEach((c) => c.setSelect({ left: 0, width: 0, top: 0, height: 0 }, false));
        if (Date.now() - lastZoom < 300) return;   // synced charts report the same drag
        lastZoom = Date.now();
        const span = Math.max(60e3, b - a);
        rangeStack.push(range);
        range = { preset: 'custom', from: Math.round(a), to: Math.round(a + span) };
        load();
    }

    /* ---------------- state change table ---------------- */

    function renderChanges() {
        const tb = $('changes');
        tb.textContent = '';
        const st = data.states;
        const end = data.last_ts ?? data.to;
        const withDate = data.to - data.from > 86400e3 || new Date(data.from).getDate() !== new Date().getDate();
        const rows = st.map((c, i) => ({ ts: c[0], state: c[1], until: i + 1 < st.length ? st[i + 1][0] : null }));
        const shown = rows.slice(-100).reverse();
        if (!shown.length) {
            const tr = el('tr');
            const td = el('td', 'No readings in this range.', 'muted');
            td.colSpan = 3;
            tr.append(td);
            tb.append(tr);
        }
        shown.forEach((r) => {
            const tr = el('tr');
            tr.append(el('td', fmtTime(r.ts, withDate)));
            const td = el('td');
            const chip = el('span', stateName(r.state), 'chip');
            chip.style.setProperty('--chip', stateColor(r.state));
            td.append(chip);
            tr.append(td);
            const ongoing = r.until === null && data.device.online && range.preset !== 'custom';
            tr.append(el('td', r.until !== null ? fmtDur(r.until - r.ts) : ongoing ? fmtDur(end - r.ts) + ', ongoing' : fmtDur(end - r.ts) + '+'));
            tb.append(tr);
        });
        $('changes-note').textContent = (data.states_truncated ? 'first ' + st.length + ' changes only · ' : '')
            + (rows.length > 100 ? 'newest 100 of ' + rows.length + ' · ' : '') + 'full data: Export CSV';
    }

    /* ---------------- controls ---------------- */

    document.querySelectorAll('#ranges button').forEach((b) => b.addEventListener('click', () => {
        if (b.dataset.range === 'custom') {
            const [from, to] = currentWindow();
            $('c-from').value = toLocalInput(from);
            $('c-to').value = toLocalInput(to);
            $('custom').hidden = !$('custom').hidden;
            return;
        }
        $('custom').hidden = true;
        rangeStack.length = 0;
        range = { preset: b.dataset.range };
        localStorage.setItem(RANGE_KEY, range.preset);
        load();
    }));

    $('custom').addEventListener('submit', (e) => {
        e.preventDefault();
        const from = new Date($('c-from').value).getTime();
        const to = new Date($('c-to').value).getTime();
        if (!(to > from)) { alert('"To" must be after "From".'); return; }
        rangeStack.push(range);
        range = { preset: 'custom', from, to };
        $('custom').hidden = true;
        load();
    });

    // Double-click a chart: back to the range before the first zoom.
    $('charts').addEventListener('dblclick', () => {
        if (!rangeStack.length) return;
        range = rangeStack[0];
        rangeStack.length = 0;
        load();
    });

    $('back').addEventListener('click', () => {
        if (!rangeStack.length) return;
        range = rangeStack.pop();
        load();
    });

    const sel = $('device');
    if (sel) sel.addEventListener('change', () => { device = sel.value; rangeStack.length = 0; load(); });

    // Size follows the page; colours follow the theme (rebuild: uPlot bakes colours in).
    let resizeTimer = null;
    new ResizeObserver(() => {
        clearTimeout(resizeTimer);
        resizeTimer = setTimeout(() => {
            if (charts) Object.values(charts).forEach((u) => u.setSize({ width: chartWidth(), height: u.height }));
        }, 100);
    }).observe($('charts'));
    const rebuild = () => { if (data) { buildCharts(); renderHead(); renderChanges(); } };
    new MutationObserver(rebuild).observe(document.documentElement, { attributes: true, attributeFilter: ['data-theme'] });
    matchMedia('(prefers-color-scheme: dark)').addEventListener('change', rebuild);

    readHash();
    if (sel) sel.value = device;
    load();
})();
