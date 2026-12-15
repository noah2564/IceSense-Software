<?php
/** Dashboard: one device's latest state and its charts over a chosen time range. */

require_once __DIR__ . '/lib/auth.php';
require_once __DIR__ . '/lib/readings.php';
require_once __DIR__ . '/lib/layout.php';

$auth    = require_login(['user']);
$devices = device_list();
$list    = array_map(fn($d) => ['id' => $d['device_id'], 'title' => device_title($d)], $devices);

page_start('Dashboard', 'dashboard', $auth,
           ['assets/vendor/uplot-1.6.32/uPlot.iife.min.js', 'assets/dashboard.js'],
           ['assets/vendor/uplot-1.6.32/uPlot.min.css']);
?>
<main class="container wide" id="dash"
      data-devices="<?= e(json_encode($list)) ?>"
      data-max-points="<?= (int)CHART_MAX_POINTS ?>"
      data-states="<?= e(json_encode(STATE_NAMES)) ?>">

<?php if (!$devices): ?>
    <section class="panel">
        <h2>No data yet</h2>
        <p>Nothing has been uploaded so far. To connect a board:</p>
        <ol>
            <?php if (is_admin($auth)): ?>
            <li>Create an API token for it under <a href="admin.php#tokens">Users &amp; tokens</a> (type API).</li>
            <?php else: ?>
            <li>Ask an administrator for an API token for the board.</li>
            <?php endif; ?>
            <li>On the board's own page, open <b>Settings → Data server</b>, enter this address and the token:
                <code><?= e(app_base_url()) ?></code></li>
            <li>The board appears here after its first upload (every 30 s by default).</li>
        </ol>
        <p class="muted small">A board without internet can still send its log through a phone (<b>Phone relay</b> on
            the board's page) or a saved file (<a href="import.php">Import</a>).</p>
    </section>
<?php else: ?>

    <section class="panel dash-head">
        <div class="dash-device">
            <?php if (count($devices) > 1): ?>
            <label class="sr-only" for="device">Device</label>
            <select id="device">
                <?php foreach ($list as $d): ?>
                    <option value="<?= e($d['id']) ?>"><?= e($d['title']) ?></option>
                <?php endforeach; ?>
            </select>
            <?php else: ?>
            <h2 id="device-title"><?= e($list[0]['title']) ?></h2>
            <?php endif; ?>
            <span class="conn" id="conn"><span class="dot" aria-hidden="true"></span><span id="conn-text">…</span></span>
        </div>
        <div class="tile-groups" id="tiles">
            <section class="tile-group n3">
                <h3 class="tile-group-title">Ice</h3>
                <div class="tiles">
                    <div class="tile"><span class="tile-label">State</span><span class="tile-value"><span class="chip" id="t-state">–</span></span></div>
                    <div class="tile"><span class="tile-label">Thickness</span><span class="tile-value" id="t-thick">–</span></div>
                    <div class="tile"><span class="tile-label">Defrost request</span><span class="tile-value" id="t-defrost">–</span></div>
                </div>
            </section>
            <section class="tile-group n2">
                <h3 class="tile-group-title">Sensors (latest)</h3>
                <div class="tiles">
                    <div class="tile"><span class="tile-label">Capacitance change</span><span class="tile-value" id="t-cap">–</span></div>
                    <div class="tile"><span class="tile-label">Resistance</span><span class="tile-value" id="t-res">–</span><span class="tile-sub" id="t-res-range"></span></div>
                </div>
            </section>
            <section class="tile-group n3">
                <h3 class="tile-group-title">Temperatures</h3>
                <div class="tiles">
                    <div class="tile"><span class="tile-label">Main PCB</span><span class="tile-value" id="t-temp">–</span></div>
                    <div class="tile"><span class="tile-label">Capacitive</span><span class="tile-value" id="t-captemp">–</span></div>
                    <div class="tile"><span class="tile-label">SoC</span><span class="tile-value" id="t-chip">–</span></div>
                </div>
            </section>
            <section class="tile-group n4">
                <h3 class="tile-group-title">Outputs</h3>
                <div class="tiles">
                    <div class="tile"><span class="tile-label">Main PCB heater</span><span class="tile-value" id="t-heater">–</span></div>
                    <div class="tile"><span class="tile-label">Capacitive heater</span><span class="tile-value" id="t-capheater">–</span></div>
                    <div class="tile"><span class="tile-label">Relay</span><span class="tile-value" id="t-relay">–</span></div>
                    <div class="tile"><span class="tile-label">Heater energy in range</span><span class="tile-value" id="t-energy">–</span></div>
                </div>
            </section>
        </div>
        <p class="muted small" id="t-meta"></p>
    </section>

    <section class="panel">
        <div class="toolbar">
            <div class="seg" role="group" aria-label="Time range" id="ranges">
                <button type="button" data-range="1m">1 min</button>
                <button type="button" data-range="5m">5 min</button>
                <button type="button" data-range="15m">15 min</button>
                <button type="button" data-range="1h">1 h</button>
                <button type="button" data-range="3h">3 h</button>
                <button type="button" data-range="6h">6 h</button>
                <button type="button" data-range="24h">24 h</button>
                <button type="button" data-range="7d">7 d</button>
                <button type="button" data-range="30d">30 d</button>
                <button type="button" data-range="custom">Custom</button>
            </div>
            <form class="custom-range" id="custom" hidden>
                <label>From <input type="datetime-local" id="c-from" required></label>
                <label>To <input type="datetime-local" id="c-to" required></label>
                <button class="btn small" type="submit">Show</button>
            </form>
            <span class="toolbar-gap"></span>
            <button type="button" class="btn small" id="back" hidden title="Back to the previous range">↩ Back</button>
            <a class="btn small" id="export" href="#">Export CSV</a>
        </div>
        <p class="readout" id="readout" aria-live="off"><span class="muted">Point at a chart to read the values · drag across it to zoom in, double-click to zoom out</span></p>

        <div class="charts" id="charts">
            <div class="chart-box">
                <h3>State, defrost request, heaters, relay</h3>
                <div id="c-timeline"></div>
                <div class="legend" id="state-legend"></div>
            </div>
            <div class="chart-box"><h3>Ice thickness <span class="unit">mm</span></h3><div id="c-thick"></div></div>
            <div class="chart-box"><h3>Capacitance change <span class="unit">% vs. baseline</span></h3><div id="c-cap"></div></div>
            <div class="chart-box">
                <h3>Resistance <span class="unit">log₁₀ Ω · band = chosen range, lines = each pull-up</span></h3>
                <div id="c-res"></div>
                <div class="legend" id="res-legend"></div>
            </div>
            <div class="chart-box">
                <h3>Temperatures <span class="unit">°C</span></h3>
                <div id="c-temp"></div>
                <div class="legend" id="temp-legend"></div>
            </div>
            <div class="chart-box">
                <h3>Heater energy <span class="unit" id="energy-unit">both heaters, from the start of the range</span></h3>
                <div id="c-energy"></div>
                <div class="legend" id="energy-legend"></div>
                <p class="muted small" id="energy-total"></p>
            </div>
            <p class="chart-empty" id="empty" hidden>No readings in this time range.</p>
        </div>
        <p class="muted small" id="chart-meta"></p>
        <p class="msg error" id="err" hidden></p>
    </section>

    <section class="panel">
        <div class="panel-head"><h2>State changes in this range</h2><span class="muted small" id="changes-note"></span></div>
        <div class="table-wrap scroll">
            <table>
                <thead><tr><th>Time</th><th>State</th><th>Lasted</th></tr></thead>
                <tbody id="changes"><tr><td colspan="3" class="muted">–</td></tr></tbody>
            </table>
        </div>
    </section>
<?php endif; ?>
</main>
<?php page_end();
