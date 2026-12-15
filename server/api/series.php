<?php
/**
 * Chart data for the dashboard (signed-in users).
 *
 *   GET api/series.php?device=<id>&from=<ms>&to=<ms>&points=<n>
 *
 * Averages into at most `points` buckets (CHART_MAX_POINTS), plus the exact
 * state changes, each heater's on-time and energy in the range (series.energy:
 * Wh used by both heaters since the range start), the device's status and its
 * newest reading.
 */

require_once __DIR__ . '/../lib/auth.php';
require_once __DIR__ . '/../lib/readings.php';

require_login(null, true);

$dev    = (string)($_GET['device'] ?? '');
$device = $dev !== '' ? device_get($dev) : null;
if (!$device) json_out(['ok' => false, 'error' => 'Unknown device.'], 404);

$now  = now_ms();
$to   = isset($_GET['to']) && is_numeric($_GET['to']) ? (int)$_GET['to'] : $now;
$from = isset($_GET['from']) && is_numeric($_GET['from']) ? (int)$_GET['from'] : $to - 86400000;
if ($from >= $to) json_out(['ok' => false, 'error' => '"from" must be before "to".'], 422);
$from = max($from, $to - 400 * 86400000);   // at most ~13 months per request
$points = min(CHART_MAX_POINTS, max(50, (int)($_GET['points'] ?? CHART_MAX_POINTS)));

$changes   = state_changes($dev, $from, $to);
$truncated = count($changes) > STATE_CHANGES_MAX;
if ($truncated) array_pop($changes);

$latest = latest_reading($dev);
$series = chart_series($dev, $from, $to, $points);
$onTime = $series['on_time'];
$energy = $series['energy_wh'];
$power  = $series['power_w'];
unset($series['on_time'], $series['energy_wh'], $series['power_w']);

json_out([
    'ok'     => true,
    'now'    => $now,
    'from'   => $from,
    'to'     => $to,
    'device' => [
        'id'        => $device['device_id'],
        'title'     => device_title($device),
        'fw'        => $device['fw'],
        'last_seen' => (int)$device['last_seen'],
        'last_live' => $device['last_live'] === null ? null : (int)$device['last_live'],
        'online'    => $device['last_live'] !== null && $now - (int)$device['last_live'] <= ONLINE_AFTER_S * 1000,
        'rssi'      => $device['last_rssi'] === null ? null : (int)$device['last_rssi'],
    ],
    'latest' => $latest ? [
        'ts'           => (int)$latest['ts'],
        'state'        => $latest['state'] === null ? null : (int)$latest['state'],
        'state_name'   => $latest['state'] === null ? null : (STATE_NAMES[(int)$latest['state']] ?? null),
        'thickness_mm' => $latest['thickness_mm'],
        'cap_delta_pct'  => $latest['cap_delta_pct'],
        'res_log10'      => $latest['res_log10'],
        'res_pullup_ohm' => $latest['res_pullup_ohm'] === null ? null : (int)$latest['res_pullup_ohm'],
        'temp_c'       => $latest['temp_c'],
        'cap_temp_c'   => $latest['cap_temp_c'],
        'chip_temp_c'  => $latest['chip_temp_c'],
        'heater_on'    => $latest['heater_on'],
        'cap_heater_on' => $latest['cap_heater_on'],
        'relay_on'     => $latest['relay_on'],
        'heater_power_w'     => $latest['heater_power_w'],
        'cap_heater_power_w' => $latest['cap_heater_power_w'],
        'defrost_request' => $latest['defrost_request'],
    ] : null,
    'series'           => $series,
    'on_time'          => $onTime,            // ms per heater, exact
    'energy_wh'        => $energy,            // {heater, cap_heater, total}: raw on-time x power_w
    'power_w'          => $power,             // {heater, cap_heater}: the device's newest reported power, used for ALL data
    'states'           => $changes,
    'states_truncated' => $truncated,
    'last_ts'          => last_ts_in($dev, $from, $to),
]);
