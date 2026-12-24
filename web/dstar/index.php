<?php
declare(strict_types=1);
/*
 * D-Star-Reflektor: Anzeige der Server-, Peering- und Routerdaten.
 * Holt alle Daten serverseitig ueber die JSON-APIs der Programme.
 */
$cfg = require __DIR__ . '/config.php';
$timeout = (int)($cfg['timeout'] ?? 3);

function api_get(string $base, string $path, int $timeout): ?array
{
    $url = rtrim($base, '/') . $path;
    if (function_exists('curl_init')) {
        $ch = curl_init($url);
        curl_setopt_array($ch, [
            CURLOPT_RETURNTRANSFER => true,
            CURLOPT_CONNECTTIMEOUT => $timeout,
            CURLOPT_TIMEOUT        => $timeout,
            CURLOPT_HTTPHEADER     => ['Accept: application/json'],
        ]);
        $data = curl_exec($ch);
        $code = (int)curl_getinfo($ch, CURLINFO_RESPONSE_CODE);
        curl_close($ch);
        if ($data === false || $code !== 200)
            return null;
    } else {
        $ctx = stream_context_create(['http' => ['timeout' => $timeout,
            'header' => "Accept: application/json\r\n"]]);
        $data = @file_get_contents($url, false, $ctx);
        if ($data === false)
            return null;
    }
    $json = json_decode((string)$data, true);
    return is_array($json) ? $json : null;
}

$srv = $cfg['sources']['server']['base'];
$con = $cfg['sources']['connector']['base'];
$rtr = $cfg['sources']['router']['base'];

$status  = api_get($srv, '/api/status', $timeout);
$clients = api_get($srv, '/api/clients', $timeout);
$heard   = api_get($srv, '/api/heard', $timeout);
$links   = api_get($con, '/api/links', $timeout);
$cstat   = api_get($con, '/api/status', $timeout);
$rstat   = api_get($rtr, '/api/status', $timeout);
$rsta    = api_get($rtr, '/api/statistics', $timeout);

function h($s): string { return htmlspecialchars((string)$s, ENT_QUOTES, 'UTF-8'); }
function dur(int $s): string {
    if ($s < 60) return $s . ' s';
    if ($s < 3600) return floor($s / 60) . ' min';
    if ($s < 86400) return floor($s / 3600) . ' h ' . floor($s % 3600 / 60) . ' min';
    return floor($s / 86400) . ' d ' . floor($s % 86400 / 3600) . ' h';
}
function age($s): string {
    if ($s === null || $s < 0) return '-';
    if ($s < 60) return $s . ' s';
    if ($s < 3600) return floor($s / 60) . ' min';
    return floor($s / 3600) . ' h';
}

$modules = '';
$per_module = [];
if ($status && isset($status['modules']))
    $modules = (string)$status['modules'];
foreach (($clients['clients'] ?? []) as $c) {
    $m = $c['module'] ?? '-';
    $per_module[$m] = ($per_module[$m] ?? 0) + 1;
}
$linked = [];
foreach (($links['links'] ?? []) as $l) {
    if (!empty($l['connected']))
        $linked[$l['module']] = true;
}
?><!DOCTYPE html>
<html lang="de"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="refresh" content="15">
<title><?= h($cfg['title']) ?> &middot; D-Star</title>
<style>
:root{--bg:#0f1216;--panel:#161b22;--line:#232a33;--fg:#d7dee7;--muted:#7d8b9c;
--accent:#7fd1f0;--ok:#4fbf7f;--bad:#d46a6a;--warn:#e0bd7a}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.45 system-ui,sans-serif}
header{padding:14px 18px;background:#12171d;border-bottom:1px solid var(--line);
display:flex;align-items:baseline;gap:14px;flex-wrap:wrap}
header h1{font-size:18px;margin:0}
header .sub{color:var(--muted);font-size:13px}
main{padding:16px 18px;display:grid;gap:14px;grid-template-columns:repeat(2,minmax(0,1fr))}
section{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:12px 14px}
section.wide{grid-column:1/-1}
h2{font-size:12px;text-transform:uppercase;letter-spacing:.08em;color:var(--muted);margin:0 0 10px}
table{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums}
th,td{text-align:left;padding:5px 6px;border-bottom:1px solid #1e242c}
th{color:var(--muted);font-weight:600;font-size:12px}
tr:last-child td{border-bottom:0}
.kv{display:grid;grid-template-columns:auto 1fr;gap:4px 14px;margin:0}
.kv dt{color:var(--muted)}.kv dd{margin:0;font-variant-numeric:tabular-nums}
.mods{display:flex;flex-wrap:wrap;gap:6px}
.mod{min-width:52px;padding:6px 8px;border:1px solid var(--line);border-radius:6px;
text-align:center;background:#12171d}
.mod b{display:block;font-size:15px}
.mod span{font-size:11px;color:var(--muted)}
.mod.up{border-color:#2f5a3f;background:#12241a}
.dot{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:6px}
.dot.ok{background:var(--ok)}.dot.bad{background:var(--bad)}.dot.warn{background:var(--warn)}
.empty{color:var(--muted);padding:6px 0}
footer{padding:10px 18px;color:var(--muted);font-size:12px;border-top:1px solid var(--line)}
@media(max-width:860px){main{grid-template-columns:1fr}}
</style></head><body>
<header>
  <h1><?= h($cfg['title']) ?></h1>
  <div class="sub">
  <?php if ($status): ?>
    up <?= h(dur((int)($status['uptime'] ?? 0))) ?> &middot;
    <?= (int)($status['clients'] ?? 0) ?> Clients &middot;
    Peers <?= (int)($cstat['links_up'] ?? 0) ?>/<?= (int)($cstat['links'] ?? 0) ?>
  <?php else: ?>
    <span style="color:var(--bad)">D-Star-Server nicht erreichbar</span>
  <?php endif; ?>
  </div>
</header>
<main>
  <section class="wide">
    <h2>Module</h2>
    <div class="mods">
    <?php if ($modules === ''): ?>
      <div class="empty">keine Module gemeldet</div>
    <?php else: foreach (str_split($modules) as $m): ?>
      <div class="mod<?= isset($linked[$m]) ? ' up' : '' ?>">
        <b><?= h($m) ?></b>
        <span><?= (int)($per_module[$m] ?? 0) ?> hier<?= isset($linked[$m]) ? ' &middot; Link' : '' ?></span>
      </div>
    <?php endforeach; endif; ?>
    </div>
  </section>

  <section class="wide">
    <h2>Letzte Aktivit&auml;t</h2>
    <?php $list = $heard['heard'] ?? [];
    if (!$list): ?>
      <div class="empty">noch kein Ruf &uuml;ber den Reflektor</div>
    <?php else: ?>
      <table><tr><th>#</th><th>Rufzeichen</th><th>Modul</th><th>Protokoll</th><th>zuletzt</th></tr>
      <?php foreach (array_slice($list, 0, 15) as $i => $e): ?>
        <tr><td><?= $i + 1 ?></td>
            <td><?= h($e['callsign'] ?? '-') ?></td>
            <td><?= h($e['module'] ?? '-') ?></td>
            <td><?= h($e['proto'] ?? '-') ?></td>
            <td>vor <?= h(age($e['age'] ?? null)) ?></td></tr>
      <?php endforeach; ?>
      </table>
    <?php endif; ?>
  </section>

  <section>
    <h2>Clients</h2>
    <?php $cl = $clients['clients'] ?? [];
    if (!$cl): ?>
      <div class="empty">niemand verbunden</div>
    <?php else: ?>
      <table><tr><th>Rufzeichen</th><th>Modul</th><th>Weg</th><th>zuletzt</th></tr>
      <?php foreach (array_slice($cl, 0, 12) as $c): ?>
        <tr><td><?= h($c['callsign'] ?? '-') ?></td>
            <td><?= h($c['module'] ?? '-') ?></td>
            <td><?= h($c['proto'] ?? '-') ?></td>
            <td>vor <?= h(age($c['seen'] ?? null)) ?></td></tr>
      <?php endforeach; ?>
      </table>
    <?php endif; ?>
  </section>

  <section>
    <h2>Peering</h2>
    <?php $lk = $links['links'] ?? [];
    if (!$lk): ?>
      <div class="empty">keine Peerliste</div>
    <?php else: ?>
      <table><tr><th>Peer</th><th>Modul</th><th>Status</th><th>rein</th><th>raus</th></tr>
      <?php foreach (array_slice($lk, 0, 14) as $l): ?>
        <tr><td><?= h($l['peer'] ?? '-') ?></td>
            <td><?= h($l['module'] ?? '-') ?></td>
            <td><span class="dot <?= !empty($l['connected']) ? 'ok' : 'bad' ?>"></span>
                <?= !empty($l['connected']) ? 'verbunden' : 'offen' ?></td>
            <td><?= (int)($l['rx'] ?? 0) ?></td>
            <td><?= (int)($l['tx'] ?? 0) ?></td></tr>
      <?php endforeach; ?>
      </table>
    <?php endif; ?>
  </section>

  <section>
    <h2>Z&auml;hler Reflektor</h2>
    <dl class="kv">
      <dt>Kopf-Rahmen rein</dt><dd><?= (int)($status['rx_header'] ?? 0) ?></dd>
      <dt>Sprachrahmen rein</dt><dd><?= (int)($status['rx_frame'] ?? 0) ?></dd>
      <dt>an Clients raus</dt><dd><?= (int)($status['tx_frame'] ?? 0) ?></dd>
      <dt>Anmeldungen</dt><dd><?= (int)($status['rx_connect'] ?? 0) ?></dd>
      <dt>verworfen</dt><dd><?= (int)($status['rx_bad'] ?? 0) ?></dd>
    </dl>
  </section>

  <section>
    <h2>Z&auml;hler Router</h2>
    <?php if (!$rsta): ?>
      <div class="empty">Router nicht erreichbar</div>
    <?php else: ?>
    <dl class="kv">
      <dt>Pakete rein</dt><dd><?= (int)($rsta['rx_packets'] ?? 0) ?></dd>
      <dt>weitergegeben</dt><dd><?= (int)($rsta['forwarded'] ?? 0) ?></dd>
      <dt>zugestellt</dt><dd><?= (int)($rsta['delivered'] ?? 0) ?></dd>
      <dt>kein Weg</dt><dd><?= (int)($rsta['dropped_noroute'] ?? 0) ?></dd>
      <dt>Routen</dt><dd><?= (int)($rstat['routes'] ?? 0) ?></dd>
    </dl>
    <?php endif; ?>
  </section>
</main>
<footer>Aktualisierung alle 15 s &middot; Daten von <?= h($cfg['sources']['server']['base']) ?>,
<?= h($cfg['sources']['connector']['base']) ?> und <?= h($cfg['sources']['router']['base']) ?></footer>
</body></html>
