<?php
declare(strict_types=1);

/* Die zentrale Registry fragt alle 30 Minuten ?callhome=true ab; der Aufruf
 * loest die Anmeldung aus (wie im Original-Dashboard). */
if (isset($_GET['callhome'])) {
    /* Protokollieren, was die Registry mitschickt (Parameter und Kopfzeilen). */
    $log = '/var/cache/xlx030/callhome_requests.log';
    $dump = date('c') . ' ' . ($_SERVER['REQUEST_METHOD'] ?? '?') . ' ' .
            ($_SERVER['REQUEST_URI'] ?? '?') . "\n  GET: " . json_encode($_GET) .
            "\n  HEAD: " . json_encode(array_filter($_SERVER, function ($k) {
                return strpos($k, 'HTTP_') === 0;
            }, ARRAY_FILTER_USE_KEY)) . "\n";
    @file_put_contents($log, $dump, FILE_APPEND);
    $forceCallHome = true;
    foreach (array('/programs/dstarconnector/callinghome.php',
                   __DIR__ . '/callinghome.php') as $f) {
        if (is_file($f)) { @include $f; break; }
    }
    unset($forceCallHome);
}
$cfg = require __DIR__ . '/config.php';
$servers = $cfg['servers'];
$current = $_GET['server'] ?? array_key_first($servers);
if (!isset($servers[$current])) { $current = array_key_first($servers); }
$base = rtrim($servers[$current]['base'], '/');
$kind = $servers[$current]['kind'] ?? 'auto';
$kindLabels = ['router' => 'Router', 'udphub' => 'udphub', 'dapnet' => 'DAPNET-Server',
               'aprs' => 'APRS-Server', 'mmdvm' => 'MMDVM-Server', 'mqtt' => 'MQTT-Server',
               'connector' => 'Connector', 'dmrlink' => 'DMR-Bruecke',
               'ais' => 'AIS-Bruecke', 'map' => 'Netz', 'winlink' => 'Winlink-Server',
               'dstar' => 'D-Star-Reflektor', 'dstarpeer' => 'D-Star-Peering',
               'dstarbridge' => 'D-Star/DMR-Bruecke'];
$badgeClass = $kindLabels[$kind] ?? 'auto';
$badgeLabel = $kindLabels[$kind] ?? 'Auto';
?><!DOCTYPE html>
<html lang="de"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>datarouter &middot; <?= htmlspecialchars($current) ?></title>
<link rel="stylesheet" href="https://unpkg.com/leaflet@1.9.4/dist/leaflet.css">
<style>
:root{--bg:#0f1216;--panel:#161b22;--line:#232a33;--fg:#d7dee7;--muted:#7d8b9c;
--accent:#5fb3d4;--ok:#4fbf7f;--bad:#d46a6a}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.5 ui-sans-serif,system-ui,sans-serif}
header{display:flex;flex-wrap:wrap;gap:12px;align-items:baseline;padding:18px 22px;
border-bottom:1px solid var(--line);background:#12161c}
h1{font-size:17px;margin:0;font-weight:600}h1 span{color:var(--accent)}
.sub{color:var(--muted);font-size:12px}
main{padding:18px 22px;display:grid;gap:18px;grid-template-columns:repeat(auto-fit,minmax(340px,1fr))}
section{background:var(--panel);border:1px solid var(--line);border-radius:10px;padding:14px 16px}
section.full{grid-column:1/-1}
section.full #ifaces{overflow-x:auto}
section.full table{min-width:900px}
section.wide{grid-column:span 2}
section.wide #routes{overflow-x:auto}
section.wide #routes table{min-width:560px}
@media (max-width:820px){section.wide{grid-column:auto}}
section.full th,section.full td{white-space:nowrap}
#ifaces td:nth-child(6){white-space:normal;word-break:break-word;min-width:200px}
#s-peers,#s-users,#s-heard,#s-msg{overflow-x:auto}
section.span2{grid-column:span 2}
@media (max-width:900px){section.span2{grid-column:auto}}
#s-peers td,#s-peers th{white-space:nowrap}
#s-users{grid-column:span 2}
#s-users td:last-child,#s-users th:last-child{min-width:150px;white-space:normal;overflow-wrap:anywhere}
@media (max-width:900px){#s-users{grid-column:auto}}
#s-peers td{white-space:normal;word-break:break-word}
#s-peers td:nth-child(2){white-space:normal;overflow-wrap:anywhere}
#s-peers td:last-child{white-space:nowrap}
#s-peers td:nth-child(3),#s-peers td:nth-child(4),#s-peers td:nth-child(5){white-space:nowrap}
section h2{font-size:12px;letter-spacing:.08em;text-transform:uppercase;color:var(--muted);
margin:0 0 10px;font-weight:600}
.kv{display:grid;grid-template-columns:auto 1fr;gap:4px 14px;font-size:13px}
.kv dt{color:var(--muted)}.kv dd{margin:0;font-variant-numeric:tabular-nums}
table{width:100%;border-collapse:collapse;font-size:13px}
th,td{text-align:left;padding:5px 8px 5px 0;border-bottom:1px solid var(--line);
font-variant-numeric:tabular-nums}
th{color:var(--muted);font-weight:500;font-size:11px;letter-spacing:.05em;text-transform:uppercase}
tr:last-child td{border-bottom:0}
.empty{color:var(--muted);font-size:13px;padding:4px 0}
.dot{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:6px}
.ok{background:var(--ok)}.bad{background:var(--bad)}
.pill{display:inline-block;padding:1px 8px;border-radius:999px;font-size:11px;
border:1px solid var(--line);color:var(--muted)}
.badge{display:inline-block;padding:2px 10px;border-radius:6px;font-size:11px;font-weight:600;
letter-spacing:.06em;text-transform:uppercase;border:1px solid}
.badge.router{color:#7fd1f0;border-color:#2b4f63;background:#12222b}
.badge.mmdvm{color:#e0bd7a;border-color:#5a4a2b;background:#241d12}
.badge.udphub{color:#8fd6a8;border-color:#2f5a3f;background:#12241a}
.badge.dapnet{color:#b9a6ea;border-color:#463a63;background:#1b1626}
.badge.aprs{color:#7fd8c9;border-color:#2b5a52;background:#102220}
.badge.mqtt{color:#a5c8e8;border-color:#33475c;background:#141c26}
.badge.dmrlink{color:#e5a76a;border-color:#5f4429;background:#26190f}
.badge.dstar{color:#c9a6ea;border-color:#4a3a63;background:#1d1726}
.badge.dstarpeer{color:#9ad6c9;border-color:#2b5a52;background:#101f1d}
.badge.dstarbridge{color:#e8c48a;border-color:#5a4a2b;background:#241d12}
.badge.winlink{color:#e8a6b8;border-color:#633a46;background:#26161c}
.mb{display:inline-block;min-width:17px;text-align:center;margin:1px 2px 1px 0;padding:1px 4px;border-radius:4px;font-size:11px;font-weight:600}
.mb.ok{background:#12241a;color:#8fd6a8;border:1px solid #2f5a3f}
.mb.bad{background:#241717;color:#d46a6a;border:1px solid #4a2828}
.mb.na{background:#1a1a1a;color:#777;border:1px solid #2a2a2a}
.mods{display:flex;flex-wrap:wrap;gap:6px}
.mod{min-width:46px;padding:6px 8px;border:1px solid #232a33;border-radius:6px;text-align:center;background:#12171d}
.mod b{display:block;font-size:14px}
.mod span{font-size:11px;color:#7d8b9c}
.mod.on{border-color:#2f5a3f;background:#12241a}
.badge.auto{color:#9aa6b4;border-color:#2a323c;background:#151a20}
select{background:#0d1117;color:var(--fg);border:1px solid var(--line);border-radius:6px;
padding:4px 8px;font:inherit}
footer{padding:10px 22px 24px;color:var(--muted);font-size:12px}.err{color:var(--bad)}
#netmap{height:480px;border:1px solid var(--line);border-radius:8px;margin-bottom:12px;background:#0d1117}
#nettree{margin-top:4px}
.leaflet-container{font:inherit}
.pos .downp{color:#8b3a3a;text-decoration:line-through}
.chips{display:flex;flex-wrap:wrap;gap:8px;margin-bottom:8px}
.chip{cursor:pointer;user-select:none;padding:2px 10px;border-radius:999px;font-size:12px;
border:1px solid var(--line);color:var(--muted)}
.chip:hover{border-color:var(--accent);color:var(--fg)}
.chip.on{background:#12222b;border-color:var(--accent);color:var(--accent)}
.frm{display:grid;gap:8px;max-width:460px}
.frm input,.frm select{background:#0d1117;color:var(--fg);border:1px solid var(--line);
border-radius:6px;padding:6px 8px;font:inherit}
.frm button{background:#12222b;color:var(--accent);border:1px solid var(--accent);
border-radius:6px;padding:6px 12px;font:inherit;cursor:pointer}
.frm button:hover{background:#18303c}
.frm .note{color:var(--muted);font-size:12px}
  ul.tree{list-style:none;margin:0;padding-left:16px}
  ul.tree ul{list-style:none;margin:0;padding-left:20px;border-left:1px solid var(--line)}
  ul.tree li{margin:3px 0}
  ul.tree .n{font-weight:600}
  ul.tree li.router>.n{color:#3fb950}
  ul.tree li.ep>.n{color:#58a6ff;font-weight:500}
  ul.tree li.down>.n{color:#8b3a3a}
  ul.tree .pos{color:var(--muted);font-size:11px}
  ul.tree .tag{color:var(--muted);font-size:10px;border:1px solid var(--line);border-radius:3px;padding:0 3px}
</style></head><body>
<header>
  <h1><span class="badge <?= htmlspecialchars($badgeClass) ?>" id="kindbadge"><?= htmlspecialchars($badgeLabel) ?></span>
    <span id="title"><?= htmlspecialchars($current) ?></span></h1>
  <div class="sub" id="hdr">lade &hellip;</div>
  <div style="margin-left:auto;display:flex;gap:10px;align-items:center">
    <label style="font-size:12px;color:var(--muted)">Aktualisierung
      <select id="refreshsel" onchange="applyRefresh(Number(this.value))" title="Automatische Aktualisierung">
        <option value="0">Aus</option>
        <option value="5">5 s</option>
        <option value="10">10 s</option>
        <option value="30">30 s</option>
        <option value="60">60 s</option>
        <option value="300">5 min</option>
      </select>
    </label>
  <?php if (count($servers) > 1): ?>
  <form method="get">
    <select name="server" onchange="this.form.submit()">
      <?php
        /* Baum: Router als oberste Ebene, alles andere haengt darunter -
         * beliebig tief (Dienst unter APRS unter Router). */
        $children = [];
        foreach ($servers as $name => $info) {
            $parent = $info['parent'] ?? '';
            $children[$parent === '' ? "\0root" : $parent][] = $name;
        }
        $emit = function ($parent, $depth) use (&$emit, $children, $servers, $current) {
            foreach ($children[$parent] ?? [] as $name) {
                $info = $servers[$name];
                $indent = str_repeat('&nbsp;&nbsp;', $depth);
                $arrow  = $depth ? '&#8627;&nbsp;' : '';
                echo '<option value="' . htmlspecialchars($name) . '"'
                   . ($name === $current ? ' selected' : '') . '>'
                   . $indent . $arrow . htmlspecialchars($name) . '</option>' . "\n";
                $emit($name, $depth + 1);
            }
        };
        $emit("\0root", 0);
      ?>
    </select>
  </form>
  <?php endif; ?>
  </div>
</header>
<main>
  <section id="s-ifaces" class="full" hidden><h2>Interfaces &amp; Verbindungen</h2><div id="ifaces"></div></section>
  <section><h2>Status</h2><dl class="kv" id="status"><dt>lade</dt><dd>&hellip;</dd></dl></section>
  <section id="s-peers" hidden><h2>Peers</h2><div id="peers"></div></section>
  <section id="s-routes" class="wide" hidden><h2>Routen</h2><div id="routes"></div></section>
  <section id="s-users" hidden><h2>Funker online</h2><div id="users"></div></section>
  <section id="s-heard" class="full" hidden><h2>Gehörte Stationen</h2><div id="heard"></div></section>
  <section id="s-msg" class="full" hidden><h2>Nachrichtenrelay</h2><div id="msg"></div></section>
  <section id="s-count" hidden><h2>Z&auml;hler</h2><div id="counts"></div></section>
  <section id="s-events" hidden><h2>Letzte Ereignisse</h2><div id="events"></div></section>
  <section id="s-send" hidden><h2>Nachricht senden</h2><div id="dapsend"></div></section>
</main>
<footer>Aktualisierung alle 5 s &middot; API via Proxy: <span id="src"><?= htmlspecialchars($current) ?></span>
&middot; zuletzt <span id="ts">&ndash;</span></footer>
<script src="https://unpkg.com/leaflet@1.9.4/dist/leaflet.js"></script>
<script>
const server = <?= json_encode($current) ?>;
const apiBase = <?= json_encode('proxy.php?server=' . rawurlencode($current) . '&path=') ?>;
const MQTT_SERVERS = <?php
  $mq = [];
  foreach ($servers as $name => $srv)
    if (($srv['kind'] ?? '') === 'mqtt') $mq[] = $name;
  echo json_encode($mq);
?>;
const WINLINK_SERVERS = <?php
  $wl = [];
  foreach ($servers as $name => $srv)
    if (($srv['kind'] ?? '') === 'winlink') $wl[] = $name;
  echo json_encode($wl);
?>;
const kindHint = <?= json_encode($kind) ?>;
const KIND_LABELS = {router:'Router', udphub:'udphub', dapnet:'DAPNET-Server',
  aprs:'APRS-Server', aprsax25:'APRS ueber Funk', mmdvm:'MMDVM-Server', mqtt:'MQTT-Server',
  dmrlink:'DMR-Bruecke', dstar:'D-Star-Reflektor', dstarpeer:'D-Star-Peering',
  dstarbridge:'D-Star/DMR-Bruecke', winlink:'Winlink-Server'};
function setHeading(section, text){
  const h = document.querySelector('#' + section + ' h2');
  if (h) h.textContent = text;
}
const q = p => apiBase + encodeURIComponent(p);

/* DMR-Kennungen ueber die Webseite in Rufzeichen aufloesen (dmrid.php). */
async function dmrNames(ids){
  const uniq = [...new Set((ids||[]).filter(x => x))];
  if (!uniq.length) return {};
  try{
    const r = await fetch('dmrid.php?ids=' + uniq.join(','), {cache:'no-store'});
    if (!r.ok) return {};
    return await r.json();
  }catch(e){ return {}; }
}
const esc = s => String(s ?? '').replace(/[&<>"']/g, c =>
  ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
function uptime(sec){sec=Number(sec)||0;const d=Math.floor(sec/86400),h=Math.floor(sec%86400/3600),
m=Math.floor(sec%3600/60),s=sec%60;if(d)return d+'d '+h+'h';if(h)return h+'h '+m+'m';
if(m)return m+'m '+s+'s';return s+'s';}
function table(cols,rows){if(!rows.length)return '<div class="empty">keine Daten</div>';
return '<table><tr>'+cols.map(c=>'<th>'+esc(c[0])+'</th>').join('')+'</tr>'+
rows.map(r=>'<tr>'+cols.map(c=>'<td>'+c[1](r)+'</td>').join('')+'</tr>').join('')+'</table>';}
async function get(p){const r=await fetch(q(p),{cache:'no-store',mode:'cors'});
if(!r.ok)throw new Error('HTTP '+r.status);return r.json();}
async function getText(p){const r=await fetch(q(p),{cache:'no-store',mode:'cors'});
if(!r.ok)throw new Error('HTTP '+r.status);return r.text();}
const show=(id,on)=>document.getElementById(id).hidden=!on;
function put(id,html){document.getElementById(id).innerHTML=html;}
const kv = pairs => pairs.map(([k,v]) => '<dt>'+esc(k)+'</dt><dd>'+esc(v)+'</dd>').join('');
const hhmmss = t => { if(!t) return '-'; const d=new Date(Number(t)*1000);
  return d.toLocaleTimeString() + ' (' + Math.max(0, Math.round(Date.now()/1000 - Number(t))) + ' s)'; };

// 64-Bit-Ziele exakt halten: die API liefert sie als JSON-Number, was in
// JavaScript die letzten Bits verlieren kann. Wir ziehen die Ziffern vor dem
// Parsen in einen String - der Router bleibt unveraendert.
async function getRoutes(){
  const r = await fetch(q('/api/routes'), {cache:'no-store', mode:'cors'});
  if (!r.ok) throw new Error('HTTP ' + r.status);
  let t = await r.text();
  t = t.replace(/"dst_id":(\d+)/g, '"dst_id":"$1"');
  return JSON.parse(t);
}
const idHex = v => BigInt(String(v)).toString(16).padStart(16, '0');

// Ziel lesbar darstellen; der Rohwert bleibt als Tooltip erhalten
function ax25Name(h){
  h = String(h).replace(/^(00)+/, '');
  if (h.length < 14) h = h.padStart(14, '0');
  let s = '';
  for (let i = 0; i < 6; i++) {
    const b = parseInt(h.substr(i*2, 2), 16);
    if (!b) break;
    s += String.fromCharCode(b);
  }
  s = s.replace(/\s+$/, '');
  const ssid = parseInt(h.substr(12, 2), 16) & 0x0f;
  return ssid ? s + '-' + ssid : s;
}
const TYPE_NAMES = {8:'AX.25', 9:'POCSAG', 10:'APRS', 11:'Winlink', 16:'MQTT', 32:'DMR', 33:'D-Star'};
// Call-ID (FNV-1a 64) -> Rufzeichen, aus Presence und Spool der Winlinkserver
let WINLINK_CALLS = {};
let WINLINK_CALLS_TS = 0;
function callIdHex(call){
  let h = 1469598103934665603n;
  for (const ch of String(call).toUpperCase()) {
    h ^= BigInt(ch.charCodeAt(0));
    h = (h * 1099511628211n) & 0xFFFFFFFFFFFFFFFFn;
  }
  if (h === 0n) h = 1n;
  return h.toString(16).padStart(16, '0');
}
async function refreshWinlinkCalls(){
  if (Date.now() - WINLINK_CALLS_TS < 30000) return;
  WINLINK_CALLS_TS = Date.now();
  const map = {};
  const add = c => { if (c) map[callIdHex(c)] = String(c).toUpperCase(); };
  for (const srv of WINLINK_SERVERS) {
    const base = 'proxy.php?server=' + encodeURIComponent(srv) + '&path=' + encodeURIComponent;
    try {
      const r = await fetch(base('/api/presence'), {cache:'no-store'});
      if (r.ok) { const j = await r.json();
        for (const p of (j.presence || [])) add(p.call); }
    } catch(e) {}
    try {
      const r = await fetch(base('/api/messages'), {cache:'no-store'});
      if (r.ok) { const j = await r.json();
        for (const m of (j.messages || [])) { add(m.from); add(m.to); } }
    } catch(e) {}
  }
  WINLINK_CALLS = map;
}
function typeLabel(t){ t = Number(t); return TYPE_NAMES[t] || ('Typ ' + t); }
function routeName(r){
  const t = Number(r.type);
  const hx = idHex(r.dst_id);
  if (t === 32) { const v = Number(r.dst_id);
    return (v >= 100000 ? 'ID ' : 'TG ') + v; }
  if (t === 33) { const v = Number(r.dst_id);
    return (v >= 65 && v <= 90) ? 'Modul ' + String.fromCharCode(v) : '0x' + hx; }
  if (t === 9)  return 'RIC ' + Number(r.dst_id);
  if (t === 11) { const v = Number(r.dst_id);
    if (!v) return 'Broadcast';
    const nm = ax25Name(hx);
    if (nm && /^[A-Z0-9][A-Z0-9\-\/]*$/.test(nm)) return nm;
    return WINLINK_CALLS[hx] ? WINLINK_CALLS[hx] : 'Call 0x' + hx; }
  if (t === 10) return Number(r.dst_id) === 0 ? 'Broadcast' : (ax25Name(hx) || '0x'+hx);
  if (t === 16) {
    if (Number(r.dst_id) === 0) return 'Broadcast (Muster)';
    const name = topicNames[hx.toLowerCase()];
    return name ? name : 'Topic 0x' + hx;
  }
  if (t === 8)  return ax25Name(hx) || ('0x' + hx);
  return '0x' + hx;
}

let routeFilter = null;
let topicNames = {};
let topicStamp = 0;

// Die MQTT-Routen tragen nur den 64-Bit-Hash des Filters. Der Broker kennt
// die Namen; hier werden sie einmal pro 15 s eingesammelt.
async function loadTopicNames(){
  if (!MQTT_SERVERS.length) return;
  if (Date.now() - topicStamp < 15000) return;
  topicStamp = Date.now();
  for (const srv of MQTT_SERVERS) {
    try {
      const r = await fetch('proxy.php?server=' + encodeURIComponent(srv) +
                            '&path=' + encodeURIComponent('/api/topics'),
                            {cache:'no-store'});
      if (!r.ok) continue;
      const j = await r.json();
      for (const t of (j.topics || []))
        if (t.hash) topicNames[String(t.hash).toLowerCase()] = t.filter;
    } catch(e) { /* Broker offline: Namen bleiben leer */ }
  }
}
let dapFormReady = false;
let peerMap = {};
let lastRoutes = [];

function renderRoutes(){
  const all = lastRoutes;
  const counts = {};
  for (const r of all) counts[r.type] = (counts[r.type] || 0) + 1;
  const order = Object.keys(counts).sort((a,b) => Number(b) - Number(a));
  let chips = '<span class="chip' + (routeFilter === null ? ' on' : '') + '" data-type="">alle ' + all.length + '</span>';
  for (const t of order) {
    const on = routeFilter !== null && Number(t) === routeFilter;
    chips += '<span class="chip' + (on ? ' on' : '') + '" data-type="' + esc(t) + '" title="Typ ' + esc(t) + '">' +
             esc(typeLabel(t)) + ' ' + counts[t] + '</span>';
  }
  const list = routeFilter === null ? all : all.filter(r => Number(r.type) === routeFilter);
  put('routes', '<div class="chips">' + chips + '</div>' +
    table([
      ['Protokoll', r => '<span class="pill" data-type="' + esc(r.type) + '" title="Typ ' + esc(r.type) + '" style="cursor:pointer">' + esc(typeLabel(r.type)) + '</span>'],
      ['Ziel', r => '<span title="0x' + esc(idHex(r.dst_id)) + '">' + esc(routeName(r)) + '</span>'],
      ['Ueber', r => { if (r.local) return r.via ? esc(r.via) : 'lokal'; const p = peerMap[r.peer]; if (!p) return esc(r.peer); return esc(r.peer) + ' \u2192 ' + esc(p.remote_host || p.addr); }],
      ['Metrik', r => esc(r.metric)],['Alter', r => esc(r.age)+' s']], list));
  document.querySelectorAll('#routes [data-type]').forEach(el => {
    el.onclick = () => {
      const t = el.dataset.type;
      routeFilter = (t === '' ? null : Number(t));
      renderRoutes();
    };
  });
}

async function renderRouter(){
  const st = await get('/api/status');
  put('status', kv([['Router',st.hostname],['Router-ID',st.router_id+' ('+st.router_id_hex+')'],
    ['Uptime',uptime(st.uptime)],
    ['Interfaces',st.interfaces],['Peers',st.peers],['Ziele',st.routes],
    ['Version',st.version],['Build',st.build||'-']]));
  show('s-ifaces',true);show('s-routes',true);show('s-count',true);
  show('s-peers',false);show('s-users',false);show('s-events',false);show('s-send',false);
  const ifs = await get('/api/interfaces');
  const pe  = await get('/api/peers');
  peerMap = {};
  for (const p of pe) peerMap[p.name] = p;

  // Eine Liste im Stil von 'show interfaces'
  const rows = [];
  for (const i of ifs) {
    rows.push({ name: i.name, proto: i.protocol, port: i.port,
                state: 'up (' + i.endpoints + ' eps)', remote: '-',
                client: i.label || '-', rx: i.rx_packets, tx: i.tx_packets });
    for (const e of (i.list || [])) {
      rows.push({ name: i.name + ':' + e.id, proto: i.protocol, port: i.port,
                  state: 'learned', remote: e.address + ':' + e.port,
                  client: e.client || '-', rx: e.rx, tx: e.tx,
                  types: e.types });
    }
  }
  for (const p of pe) {
    rows.push({ name: p.name, proto: p.transport, port: p.port,
                state: p.connected ? 'connected' : 'closed',
                remote: p.remote_host || p.addr,
                client: p.client || '-', rx: p.rx, tx: p.tx,
                types: p.types });
  }

  put('ifaces', table([
    ['Interface', r => esc(r.name)],
    ['Proto', r => esc(r.proto)],
    ['Port', r => esc(r.port)],
    ['State', r => r.state.indexOf('connected') === 0 || r.state.indexOf('up') === 0 ||
        r.state.indexOf('learned') === 0
        ? '<span class="dot ok"></span>' + esc(r.state)
        : '<span class="dot bad"></span>' + esc(r.state)],
    ['Remote', r => esc(r.remote)],
    ['Client', r => {
        const t = (r.types === undefined || r.types === null) ? null : String(r.types);
        let tip = 'Client: ' + (r.client || '-');
        if (t !== null && t !== '') tip += '\nTypen: ' + t;
        else if (t === '') tip += '\nTypen: keine gemeldet (bekommt nichts)';
        tip += '\nRemote: ' + (r.remote || '-');
        if (r.rx !== undefined) tip += '\nRX: ' + r.rx + '   TX: ' + r.tx;
        return '<span title="' + esc(tip) + '">' + esc(r.client || '-') + '</span>' +
               (t ? ' <span class="pill" title="gemeldete Typen">' + esc(t) + '</span>' : '');
    }],
    ['RX', r => esc(r.rx)],
    ['TX', r => esc(r.tx)],
  ], rows));
  await loadTopicNames();
  lastRoutes = await getRoutes();
  await refreshWinlinkCalls();
  lastRoutes.sort((a,b) => Number(b.type) - Number(a.type));
  renderRoutes();
  const cs = await get('/api/statistics');
  put('counts','<dl class="kv">'+kv([
    ['RX Pakete',cs.rx_packets],['TX Pakete',cs.tx_packets],['Weitergeleitet',cs.forwarded],
    ['Lokal zugestellt',cs.delivered],['Routing RX',cs.routing_rx],['Routing TX',cs.routing_tx],
    ['Heartbeats',cs.heartbeats],['verworfen Schleife',cs.dropped_loop],
    ['verworfen Hops',cs.dropped_hop],['verworfen alt',cs.dropped_old],
    ['verworfen reserviert',cs.dropped_reserved],['verworfen defekt',cs.dropped_malformed],
    ['verworfen kein Weg',cs.dropped_noroute]])+'</dl>');
}

async function renderMmdvm(){
  const st = await get('/api/status');
  put('status', kv([['Programm',(st.program||'')+' '+(st.version||'')],
    ['Build',st.build||'-'],['Uptime',uptime(st.uptime)],
    ['Hotspot-Port',st.hotspot_port??'-'],['Router',st.router??'-'],['Transport',st.transport??'-'],
    ['Login',st.auth??'-'],['Peers',st.peers??'-'],['Funker',st.users??'-'],
    ['Talkgroups',(st.talkgroups||[]).join(', ')||'-'],['Frames an Router',st.to_router??'-'],
    ['Frames an Peers',st.to_peers??'-'],['Verworfen',st.dropped??'-'],
    ['Rahmen N (Verlust)',(st.seq_frames??'-')+' Frames, '+(st.seq_gaps??'-')
      +' fehlend, '+(st.seq_dups??'-')+' doppelt']]));
  show('s-peers',true);show('s-users',true);show('s-events',true);show('s-count',false);
  /* Peers ueber die volle Breite, die Funker-Liste darunter einsortieren */
  document.getElementById('s-peers').classList.add('span2');
  document.getElementById('s-users').style.order = '9';
  document.getElementById('s-events').className = 'wide';
  show('s-ifaces',false);show('s-routes',false);show('s-send',false);
  const pr = await get('/api/peers');
  const us = await get('/api/users');
  const names = await dmrNames([...(pr.peers||[]).map(p=>p.id),
                                ...(us.users||[]).map(u=>u.id)]);
  const callOf = (id, own) => own || names[id] || '';
  const tgList = a => (a && a.length) ? a.join(', ') : '<span class="pill">keine</span>';
  put('peers', table([['ID',p=>esc(p.id)],
    ['Call',p=>{const c=callOf(p.id,p.callsign);return c?esc(c):'<span class="pill">unbekannt</span>';}],
    ['Adresse',p=>esc(p.address)],
    ['Login',p=>'<span class="dot '+(p.logged_in?'ok':'bad')+'"></span>'+(p.logged_in?'ja':'nein')],
    ['TS1',p=>tgList(p.ts1)],
    ['TS2',p=>tgList(p.ts2)],
    ['RX',p=>esc(p.rx_frames)],['TX',p=>esc(p.tx_frames)]], pr.peers||[]));
  put('users', table([['ID',u=>esc(u.id)],
    ['Call',u=>{const c=callOf(u.id,u.callsign);return c?esc(c):'-';}],['TG',u=>esc(u.tg)],
    ['Slot',u=>esc(u.slot)],['spricht',u=>u.talking?'<span class="dot ok"></span>ja':'nein']], us.users||[]));
  const ev = await get('/api/events');
  put('events', table([['Zeit',e=>esc(e.time)],['Art',e=>esc(e.kind)],['ID',e=>esc(e.id)],
    ['Detail',e=>esc(e.detail)]], (ev.events||[]).slice(0,12)));
}

async function renderUdphub(){
  const st = await get('/api/status');
  put('status', kv([
    ['Programm',(st.service||'udphub')+' '+(st.version||'')],
    ['Build',st.build||'-'],
    ['Uptime',uptime(st.uptime)],['User-Port',st.port??'-'],
    ['Funker online',st.users??'-'],['max. Eintraege',st.max_users??'-'],
    ['peer-to-peer',st.peer_to_peer?'ja':'nein'],
    ['Router',st.router?((st.router_address||'')+':'+(st.router_port||'')):'aus']]));
  show('s-ifaces',false);show('s-routes',false);show('s-peers',false);show('s-events',false);
  show('s-users',true);show('s-count',false);show('s-send',false);
  setHeading('s-users','Funker online');
  const us = await get('/api/users');
  put('users', table([
    ['Call',u=>esc(u.call)],
    ['Art',u=>u.static?'<span class="pill">statisch</span>':'dynamisch'],
    ['Adresse',u=>esc(u.address+':'+u.port)],
    ['zuletzt gehoert',u=>esc(hhmmss(u.last_heard))],
    ['RX',u=>esc(u.frames_in)],['TX',u=>esc(u.frames_out)],
    ['Broadcast in',u=>u.broadcast_in?'ja':'-'],
    ['Broadcast out',u=>u.broadcast_out?'ja':'-']], us));
}

async function renderDapnet(){
  const st = await get('/api/status');
  put('status', kv([
    ['Programm',(st.service||'dapnetserver')+' '+(st.version||'')],
    ['Build',st.build||'-'],
    ['Uptime',uptime(st.uptime)],['Core-Port',st.listen_port??'-'],
    ['Gateways',st.gateways??'-'],['RICs',st.gateway_rics??'-'],
    ['RIC-Map',st.ric_map_entries??'-'],
    ['Router',st.router?'verbunden':'aus']]));
  show('s-ifaces',false);show('s-routes',false);show('s-count',false);show('s-events',false);
  show('s-peers',true);show('s-users',false);
  setHeading('s-peers','Gateways');
  show('s-send',true);
  if (!dapFormReady) {
    dapFormReady = true;
    put('dapsend', '<div class="frm">' +
      '<input id="dapRic" placeholder="RIC" inputmode="numeric">' +
      '<input id="dapText" placeholder="Text (max. 190 Zeichen)">' +
      '<select id="dapFunc">' +
        '<option value="0">Funktion 0 (alphanumerisch)</option>' +
        '<option value="1">Funktion 1</option>' +
        '<option value="2">Funktion 2</option>' +
        '<option value="3">Funktion 3 (numerisch)</option>' +
      '</select>' +
      '<button id="dapSend">Senden</button>' +
      '<div class="note" id="dapNote">Geht an alle Gateways, die die RIC abonniert haben.</div>' +
    '</div>');
    document.getElementById('dapSend').onclick = async () => {
      const ric = (document.getElementById('dapRic').value || '').trim();
      const text = document.getElementById('dapText').value || '';
      const func = document.getElementById('dapFunc').value;
      const note = document.getElementById('dapNote');
      const btn = document.getElementById('dapSend');
      if (!ric) { note.textContent = 'RIC fehlt'; return; }
      btn.disabled = true;
      note.textContent = 'sende ...';
      try {
        const body = new URLSearchParams({ric, func, text});
        const r = await fetch(q('/api/send'), {method:'POST', mode:'cors',
          headers:{'Content-Type':'application/x-www-form-urlencoded'}, body});
        const j = await r.json();
        note.textContent = r.ok
          ? 'gesendet an ' + (j.sent ?? 0) + ' Gateway(s)'
          : 'Fehler: ' + (j.error || r.status);
      } catch(e) { note.textContent = 'Fehler: ' + e.message; }
      btn.disabled = false;
    };
  }
  const gw = await get('/api/gateways');
  put('peers', table([
    ['Call',g=>esc(g.call)],
    ['seit',g=>esc(hhmmss(g.connected_since))],
    ['RICs',g=>esc((g.rics||[]).join(', '))]], gw));
  let dcalls = [];
  try { const c = await get('/api/calls'); dcalls = c.calls || []; } catch(e) {}
  show('s-events',true); setHeading('s-events','Letzte Rufe');
  put('events', table([
    ['zuletzt', r=>r.ago!==undefined?uptime(r.ago)+' her':'-'],
    ['RIC', r=>esc(r.ric)],
    ['Funktion', r=>esc(r.func??'-')],
    ['Text', r=>esc(r.text||'')],
    ['Gateways', r=>esc(r.gateways??'-')]], dcalls));
}

async function renderMqtt(){
  const st = await get('/api/status');
  put('status', kv([
    ['Programm',(st.program||'mqttserver')+' '+(st.version||'')],
    ['Build',st.build||'-'],
    ['Uptime',uptime(st.uptime)],
    ['MQTT-Port',st.port??'-'],
    ['Clients',st.clients??'-'],
    ['Abonnements',st.subscriptions??'-'],
    ['Router',st.router_connected?'verbunden':'getrennt'],
    ['von Clients',st.from_clients??'-'],
    ['vom Router',st.from_router??'-'],
    ['an Clients',st.to_clients??'-'],
    ['an Router',st.to_router??'-']]));
  show('s-ifaces',false);show('s-routes',false);show('s-count',false);
  show('s-events',false);show('s-send',false);
  show('s-peers',true);show('s-users',true);
  setHeading('s-peers','MQTT-Clients');
  setHeading('s-users','Topics');
  const cl = await get('/api/clients');
  const list = cl.clients || [];
  put('peers', table([
    ['#',c=>esc(c.id)],
    ['Client-ID',c=>c.client?esc(c.client):'<span class="pill">anonym</span>'],
    ['Abos',c=>esc((c.topics||[]).length)],
    ['Benutzer',c=>c.user?esc(c.user):'-'],
    ['RX',c=>esc(c.rx)],['TX',c=>esc(c.tx)],
    ['seit',c=>{const d=new Date(Number(c.since)*1000);
      return '<span title="'+esc(d.toLocaleString())+'">'+esc(d.toLocaleTimeString('de-AT',{hour:'2-digit',minute:'2-digit'}))+'</span>';}]], list));
  const withTopics = list.filter(c => (c.topics||[]).length);
  put('users', withTopics.length
    ? withTopics.map(c => '<div style="margin-bottom:8px">'+
        '<span class="sub">'+esc(c.client||('Client '+c.id))+'</span> '+
        (c.topics||[]).map(t=>'<span class="pill" style="display:inline-block;margin:2px 4px 0 0">'+esc(t)+'</span>').join('')+
        '</div>').join('')
    : '<div class="empty">keine Abonnements</div>');
}
async function renderConnector(st){
  const skip = ['program','version','build','uptime','time','last_heard'];
  const pairs = [['Programm',(st.program||'connector')+' '+(st.version||'')],
                 ['Build',st.build||'-'],['Uptime',uptime(st.uptime)]];
  const FIELD_LABELS = {broker:'Broker erreichbar', broker_connected:'Broker erreichbar',
    router_connected:'Router erreichbar', subscribe:'Abonnements',
    to_router:'Nachrichten an Router', to_broker:'Nachrichten an Broker',
    upstream_connected:'Upstream erreichbar', dapnet_connected:'DAPNET-Core erreichbar',
    master_connected:'Master erreichbar', server:'Verbundener Server',
    server_spec:'Server (Konfiguration)'};
  const pretty = k => FIELD_LABELS[k] || k.replace(/_/g, ' ').replace(/^./, ch => ch.toUpperCase());
  for (const k of Object.keys(st)) {
    if (skip.indexOf(k) !== -1) continue;
    const v = st[k];
    let shown;
    if (v === null || v === undefined) shown = '-';
    else if (typeof v === 'boolean') shown = v ? 'ja' : 'nein';
    else if (typeof v === 'object') shown = JSON.stringify(v);
    else shown = String(v);
    pairs.push([pretty(k), shown]);
  }
  put('status', kv(pairs));
  show('s-ifaces',false);show('s-routes',false);show('s-peers',false);
  show('s-count',false);show('s-users',false);show('s-send',false);
  const lh = Array.isArray(st.last_heard) ? st.last_heard : null;
  let ccalls = null;
  if (!lh) { try { const c = await get('/api/calls'); ccalls = c.calls || []; } catch(e) {} }
  if (lh) {
    show('s-events',true); setHeading('s-events','Last Heard ('+lh.length+')');
    put('events', table([
      ['zuletzt', r=>r.ago!==undefined?uptime(r.ago)+' her':'-'],
      ['Station', r=>esc(r.call||'-')],
      ['Ziel', r=>esc(r.dest||'-')],
      ['Pfad', r=>esc(r.path||'-')],
      ['Pakete', r=>esc(r.packets??0)],
      ['Richtung', r=>r.from_upstream?'APRS-IS → Router':'Router → APRS-IS']], lh));
  } else if (ccalls) {
    show('s-events',true); setHeading('s-events','Letzte Rufe ('+ccalls.length+')');
    put('events', table([
      ['zuletzt', r=>r.ago!==undefined?uptime(r.ago)+' her':'-'],
      ['Richtung', r=>r.dir==='core'?'Core → Router':'Router → Gateway'],
      ['RIC', r=>esc(r.ric)],
      ['Funktion', r=>esc(r.func??'-')],
      ['Text', r=>esc(r.text||'')]], ccalls));
  } else show('s-events',false);
}

async function renderAprs(){
  const st = await get('/api/status');
  put('status', kv([
    ['Programm',(st.service||'aprsserver')+' '+(st.version||'')],
    ['Build',st.build||'-'],
    ['Uptime',uptime(st.uptime)],['Listen-Port',st.listen_port??'-'],
    ['Clients',st.clients??'-'],
    ['Router',st.router?'verbunden':'aus']]));
  show('s-ifaces',false);show('s-routes',false);show('s-peers',false);
  show('s-count',false);show('s-events',false);show('s-users',true);
  show('s-send',false);show('s-heard',true);show('s-msg',true);

  setHeading('s-users','APRS-Verbindungen');
  const cl = await get('/api/clients');
  const rows = Array.isArray(cl) ? cl : [];
  put('users', table([
    ['Funker',c=>esc(c.callsign||'-')],
    ['Peer',c=>esc(c.address||'-')],
    ['seit',c=>c.connected_at?uptime(Math.max(0,Math.floor(Date.now()/1000)-c.connected_at)):'-'],
    ['rein',c=>esc(c.lines_in??0)],
    ['raus',c=>esc(c.lines_out??0)],
    ['Software',c=>c.software?esc(c.software):'<span class="pill">unbekannt</span>'],
    ['Filter',c=>{const f=String(c.filter||'');return f?esc(f):'<span class="pill">kein Filter</span>';}],
    ['geh\u00f6rt',c=>c.last_line?esc(String(c.last_line).replace(/[^\x20-\x7e]/g,'\u00b7')):'-']], rows));

  let hd=null;
  try { hd = await get('/api/heard'); } catch(e) { hd = null; }
  hd = hd ? (Array.isArray(hd) ? ((hd[0]||{}).heard||[]) : (hd.heard||[])) : [];
  hd.sort((a,b)=>(a.ago??0)-(b.ago??0));
  const LIMIT = 25;
  const shown = hd.slice(0,LIMIT);
  const cols = [
    ['Station',h=>esc(h.call||'-')],
    ['zuletzt',h=>'vor '+uptime(h.ago)],
    ['Pakete',h=>esc(h.packets??0)],
    ['Pos',h=>h.has_pos?esc(Number(h.lat).toFixed(2))+'/'+esc(Number(h.lon).toFixed(2)):'-'],
    ['Ziel',h=>esc(h.dest||'-')],
    ['Path',h=>h.path?esc(h.path):'-']];
  setHeading('s-heard','Gehörte Stationen ('+hd.length+')');
  const mehr = hd.length>shown.length ? ' <span class="sub">(neueste '+shown.length+' von '+hd.length+')</span>' : '';
  put('heard', hd.length ? mehr + table(cols, shown)
        : '<div class="empty">noch keine Gehoertenliste</div>');

  let ms=null;
  try { ms = await get('/api/messages'); } catch(e) { ms = null; }
  ms = ms ? (Array.isArray(ms) ? ((ms[0]||{}).messages||[]) : (ms.messages||[])) : [];
  ms = ms.slice().reverse().slice(0,30);
  setHeading('s-msg','Nachrichtenrelay ('+ms.length+')');
  put('msg', table([
    ['von',m=>esc(m.from||'-')],
    ['an',m=>esc(m.to||'-')],
    ['vor',m=>uptime(m.ago)],
    ['Ack',m=>m.ack?esc(m.ack):'-'],
    ['Text',m=>esc(String(m.text||'').slice(0,70))]], ms));
}

async function renderAprsAx25(){
  const st = await get('/api/status');
  put('status', kv([
    ['Programm',(st.program||'aprsax25bridge')+' '+(st.version||'')],
    ['Build',st.build||'-'],
    ['Uptime',uptime(st.uptime)],
    ['UDP-Port',st.udp_port??'-'],
    ['Rahmen',st.rx_frames??'-'],
    ['an APRS',st.tx_aprs??'-'],
    ['verworfen',(st.drops_short??0)+(st.drops_ctrl??0)+(st.drops_pid??0)+(st.drops_build??0)]]));
  show('s-heard',true);show('s-users',false);show('s-peers',false);
  show('s-ifaces',false);show('s-routes',false);show('s-count',false);
  show('s-events',false);show('s-send',false);show('s-msg',false);

  let hd=null;
  try { hd = await get('/api/heard'); } catch(e) { hd = null; }
  hd = hd ? (Array.isArray(hd) ? ((hd[0]||{}).heard||[]) : (hd.heard||[])) : [];
  hd.sort((a,b)=>(a.ago??0)-(b.ago??0));
  const shown = hd.slice(0,25);
  setHeading('s-heard','\u00fcber Funk geh\u00f6rt ('+hd.length+')');
  put('heard', hd.length ? table([
    ['Station',h=>esc(h.call||'-')],
    ['zuletzt',h=>'vor '+uptime(h.ago)],
    ['Pakete',h=>esc(h.packets??0)],
    ['Ziel',h=>esc(h.dest||'-')],
    ['Pfad',h=>h.path?esc(h.path):'-']], shown)
    : '<div class="empty">noch nichts \u00fcber Funk geh\u00f6rt</div>');
}


let netMap = null, netLayer = null, netFitted = false, netBounds = null;
function fitNet(){
  if (netMap && netBounds && netBounds.isValid()) {
    if (netBounds.getNorthEast().equals(netBounds.getSouthWest())) netMap.setView(netBounds.getCenter(), 10);
    else netMap.fitBounds(netBounds.pad(0.25));
  }
}
async function renderMap(){
  const st = await get('/api/status');
  const t  = await get('/api/topology');
  const raw = t.nodes || [];
  const edges = t.edges || [];

  show('s-ifaces',false);show('s-peers',false);show('s-routes',false);
  show('s-users',false);show('s-msg',false);show('s-count',false);
  show('s-events',false);show('s-send',false);
  show('s-heard',true);
  setHeading('s-heard','Netz');

  /* Dienstnamen auf das Programm kuerzen: der Heartbeat traegt
   * "<programm> <version> <datum>", sonst gibt es pro Neustart einen
   * neuen Knoten. */
  const shortOf = full => String(full).split(' ')[0];
  const byName = {};
  const alias = {};
  raw.forEach(n => {
    const short = (n.kind === 'service') ? shortOf(n.name) : n.name;
    alias[n.name] = short;
    if (!byName[short]) byName[short] = Object.assign({}, n, {name: short});
    else if (n.up) byName[short].up = true;
  });
  const keyOf = full => alias[full] || shortOf(full);

  const adj = {};
  const link = (a,b) => {
    if (!adj[a]) adj[a] = [];
    if (adj[a].indexOf(b) < 0) adj[a].push(b);
  };
  edges.forEach(e => link(keyOf(e.from), keyOf(e.to)));

  put('status', kv([
    ['Dienst','map ' + (st.version||'')],
    ['Build', st.build||'-'],
    ['Uptime', uptime(st.uptime)],
    ['Router-Verbindung', st.router_connected ? 'verbunden' : 'getrennt'],
    ['Knoten', Object.keys(byName).length],
    ['Verbindungen', edges.length]]));

  /* ---- grafische Karte (OpenStreetMap/Leaflet) ---- */
  if (!document.getElementById('netmap')) {
    put('heard', '<div id="netmap"></div><div id="nettree"></div>');
    netMap = L.map('netmap', {scrollWheelZoom:true});
    L.tileLayer('https://tile.openstreetmap.org/{z}/{x}/{y}.png', {
      maxZoom: 19,
      attribution: '&copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a> contributors'
    }).addTo(netMap);
    netLayer = L.layerGroup().addTo(netMap);
    L.control.scale({imperial:false}).addTo(netMap);
    netMap.setView([48.2, 15.6], 7);
    netFitted = false;
  }
  netLayer.clearLayers();

  const posOf = name => {
    const n = byName[name];
    if (n && typeof n.lat === 'number' && typeof n.lon === 'number') return [n.lat, n.lon];
    return null;
  };

  const seenEdge = {};
  edges.forEach(e => {
    const a = keyOf(e.from), b = keyOf(e.to);
    const pa = posOf(a), pb = posOf(b);
    if (!pa || !pb) return;
    const k = a < b ? a+'|'+b : b+'|'+a;
    if (seenEdge[k]) return;
    seenEdge[k] = 1;
    L.polyline([pa, pb], {
      color: e.up ? '#3fb950' : '#f85149',
      weight: 3, opacity: e.up ? 0.85 : 0.6,
      dashArray: e.up ? null : '6 6'
    }).addTo(netLayer);
  });

  netBounds = L.latLngBounds([]);
  /* Router am selben Standort zu einem Gruppenmarker zusammenfassen. */
  const posGroups = {};
  Object.keys(byName).forEach(name => {
    if (byName[name] && byName[name].kind === 'service') return; /* Dienste stehen beim Router */
    const p = posOf(name);
    if (!p) return;
    const k = p[0].toFixed(6) + ',' + p[1].toFixed(6);
    if (!posGroups[k]) posGroups[k] = {pos: p, names: []};
    posGroups[k].names.push(name);
  });
  Object.keys(posGroups).forEach(k => {
    const grp = posGroups[k];
    const names = grp.names;
    const ups = names.filter(nm => byName[nm] && byName[nm].up);
    const allUp = ups.length === names.length;
    const anyUp = ups.length > 0;
    const color = allUp ? '#3fb950' : (anyUp ? '#d29922' : '#f85149');
    const marker = L.circleMarker(grp.pos, {
      radius: names.length > 1 ? 11 : 9, color: '#ffffff', weight: 2,
      fillColor: color, fillOpacity: 0.95
    }).addTo(netLayer);
    marker.bindTooltip(esc(names.join(' / ')), {permanent: true, direction: 'top', offset: [0, -9]});
    const blocks = names.map(name => {
      const n = byName[name];
      const kids = adj[name] || [];
      const services = kids.filter(x => byName[x] && byName[x].kind === 'service');
      const peers = kids.filter(x => !(byName[x] && byName[x].kind === 'service'));
      let h = '<b>' + esc(name) + '</b> — ' + (n.up ? 'online' : 'offline');
      if (peers.length) h += '<br>Peers: ' + peers.map(pn => {
        const pi = byName[pn];
        return (pi && !pi.up) ? '<s style="color:#8b3a3a">' + esc(pn) + '</s>' : esc(pn);
      }).join(', ');
      if (services.length) {
        h += '<br>Dienste (' + services.length + '):<br>' + services.map(s => {
          const sv = byName[s] || {};
          return (sv.up ? '&#9679; ' : '&#9675; ') + esc(s);
        }).join('<br>');
      }
      return h;
    });
    marker.bindPopup(blocks.join('<hr style="border-color:#232a33;margin:4px 0">'));
    netBounds.extend(grp.pos);
  });

  if (netBounds.isValid() && !netFitted) { fitNet(); netFitted = true; }

  /* ---- Baumdarstellung unter der Karte ---- */
  const kindOf = name => (byName[name] ? byName[name].kind : 'router');
  const item = (name) => {
    const n = byName[name] || {name:name, kind:'router', up:1};
    const kids = adj[name] || [];
    const services = kids.filter(k => kindOf(k) === 'service');
    const peers = kids.filter(k => kindOf(k) !== 'service');

    let h = '<li class="' + (n.up ? 'router' : 'router down') + '">';
    h += '<span class="n">' + esc(name) + '</span>';
    if (peers.length)
      h += ' <span class="pos">↔ ' + peers.map(pn => { const pi = byName[pn];
        return (pi && !pi.up) ? '<span class="downp">' + esc(pn) + ' (down)</span>' : esc(pn); }).join(', ') + '</span>';
    if (services.length) {
      h += '<ul>' + services.map(sv => {
        const sn = byName[sv] || {up:1};
        return '<li class="ep' + (sn.up ? '' : ' down') + '"><span class="n">' +
               esc(sv) + '</span> <span class="tag">Dienst</span></li>';
      }).join('') + '</ul>';
    }
    return h + '</li>';
  };

  const routerNames = Object.keys(byName)
    .filter(k => byName[k].kind === 'router')
    .sort((a,b) => a.localeCompare(b));

  const treeHtml = routerNames.length
    ? '<ul class="tree">' + routerNames.map(item).join('') + '</ul>'
    : '<div class="empty">noch keine Ankündigungen empfangen</div>';
  const treeEl = document.getElementById('nettree');
  if (treeEl) treeEl.innerHTML = treeHtml;
  show('s-heard',true);
}

async function renderAis(){
  const st = await get('/api/status');
  put('status', kv([
    ['Programm',(st.program||'aisbridge')+' '+(st.version||'')],
    ['Build',st.build||'-'],
    ['Uptime',uptime(st.uptime)],
    ['Quelle',st.source==='router' ? 'Router (Typ 16)' : ('MQTT '+(st.mqtt||'-'))],
    ['Topic',st.topic||'-'],
    ['Absender',(st.call||'-')+'>'+(st.dest||'-')],
    ['Meldungen / Objekte',(st.messages??0)+' / '+(st.objects??0)],
    ['an APRS / Doppelte',(st.sent??0)+' / '+(st.dupes??0)],
    ['verworfen / Fehler',(st.skipped??0)+' / '+(st.send_fail??0)]]));
  show('s-heard',true);show('s-users',false);show('s-peers',false);
  show('s-ifaces',false);show('s-routes',false);show('s-count',false);
  show('s-events',false);show('s-send',false);show('s-msg',false);

  let ob=null;
  try { ob = await get('/api/objects'); } catch(e) { ob = null; }
  ob = ob ? (ob.objects||[]) : [];
  ob.sort((a,b)=>(a.ago??0)-(b.ago??0));
  setHeading('s-heard','AIS-Objekte ('+ob.length+')');
  put('heard', ob.length ? table([
    ['Objekt',o=>esc(o.object||'-')],
    ['Absender',o=>esc(o.call||'-')],
    ['zuletzt',o=>'vor '+uptime(o.ago)],
    ['gesendet',o=>esc(o.sent??0)]], ob.slice(0,30))
    : '<div class="empty">noch keine AIS-Objekte</div>');
}

async function renderDmrlink(){
  const st = await get('/api/status');
  const f = (st.rx_frames||0)+(st.tx_frames||0);
  const g = (st.rx_gaps||0)+(st.tx_gaps||0);
  const d = (st.rx_dups||0)+(st.tx_dups||0);
  let verdict = 'noch kein Verkehr ueber die Bruecke';
  if (f > 0) {
    if (!g && !d) verdict = 'sauber: keine Luecken, keine Doppel in ' + f + ' Frames';
    else if (d > g) verdict = 'Doppel ueberwiegen (' + d + ' doppelt, ' + g + ' fehlend): derselbe Frame kommt mehrfach';
    else if (g > d) verdict = 'Luecken ueberwiegen (' + g + ' fehlend, ' + d + ' doppelt): Frames gehen auf dieser Strecke verloren';
    else verdict = 'Luecken und Doppel gleich hoch (' + g + ' / ' + d + ')';
  }
  put('status', kv([
    ['Programm', (st.program||'dmrinterlink') + ' ' + (st.version||'')],
    ['Build', st.build||'-'],
    ['Uptime', uptime(st.uptime)],
    ['Master', st.master||'-'],
    ['Router', st.router||'-'],
    ['Talkgroups', st.talkgroups??'-'],
    ['Sprachframes rein/raus', (st.voice_rx??0) + ' / ' + (st.voice_tx??0)],
    ['an Router / vom Router', (st.to_router??'-') + ' / ' + (st.from_router??'-')],
    ['verworfen / Sendefehler', (st.dropped??0) + ' / ' + (st.tx_fail??0)],
    ['Befund', verdict]]));
  show('s-ifaces',false);show('s-routes',false);show('s-peers',false);
  show('s-users',false);show('s-send',false);
  show('s-count',true); setHeading('s-count','Sequenz je Richtung');
  put('counts', table([
    ['Richtung', r=>esc(r[0])],
    ['Frames', r=>esc(r[1])],
    ['Luecken', r=>esc(r[2])],
    ['Doppel', r=>esc(r[3])]], [
    ['IPSC2 \u2192 Router', st.rx_frames??0, '-', '-'],
    ['Router \u2192 IPSC2', st.tx_frames??0, st.tx_gaps??'-', st.tx_dups??'-']]));
  const cl = (st.calls||[]).slice().sort((a,b) =>
    (Number(a.age)||0) - (Number(b.age)||0)).slice(0,32);
  show('s-events',true); setHeading('s-events','Rufe ueber die Bruecke (neueste zuerst)');
  put('events', table([
    ['Quelle', r=>esc(r.src)],
    ['Ziel', r=>esc(r.dst)],
    ['Frames', r=>esc(r.frames)+' / '+esc(r.expected??'-')],
    ['Verlust', r=>(r.loss===undefined||r.loss===null)?'-':
        '<span class="dot '+(r.loss<5?'ok':(r.loss<20?'':'bad'))+'"></span>'+esc(r.loss)+' %'],
    ['Art', r=>r.individual?'Einzel':'Gruppe'],
    ['Dauer', r=>esc(r.span??'-')+' s'],
    ['Takt', r=>{const sp=Number(r.span)||0,f=Number(r.frames)||0;
        return sp>0?(f/sp).toFixed(1)+' /s':'-';}],
    ['zuletzt', r=>uptime(r.age)+' her']], cl));
}


async function renderDstar(st){
  const cl = await get('/api/clients');
  let heard = {heard:[]};
  try { heard = await get('/api/heard'); } catch(e) {}
  const clients = cl.clients || [];
  const perModule = {};
  for (const c of clients) perModule[c.module||'-'] = (perModule[c.module||'-']||0)+1;

  put('status', kv([
    ['Programm', (st.program||'dstarsserver')+' '+(st.version||'')],
    ['Build', st.build||'-'], ['Uptime', uptime(st.uptime)],
    ['Reflektor', st.reflector||'-'],
    ['Module', st.modules||'-'],
    ['Clients', st.clients??clients.length],
    ['Anmeldungen', st.rx_connect??'-'],
    ['verworfen', st.rx_bad??'-']]));

  show('s-ifaces',false);show('s-routes',false);show('s-send',false);
  show('s-users',true); setHeading('s-users','Clients am Reflektor');
  put('users', table([
    ['Rufzeichen', c=>esc(c.callsign||'-')],
    ['Modul', c=>esc(c.module||'-')],
    ['Weg', c=>esc(c.proto||'-')],
    ['Adresse', c=>esc(c.address||'-')],
    ['zuletzt', c=>'vor '+uptime(c.seen??0)]], clients));

  show('s-events',true); setHeading('s-events','Letzte Aktivitaet');
  const rows = (heard.heard||[]).slice(0,15).map((e,i)=>({n:i+1, ...e}));
  put('events', table([
    ['#', e=>esc(e.n)],
    ['Rufzeichen', e=>esc(e.callsign||'-')],
    ['Modul', e=>esc(e.module||'-')],
    ['Protokoll', e=>esc(e.proto||'-')],
    ['zuletzt', e=>'vor '+uptime(e.age??0)]], rows));

  show('s-count',true); setHeading('s-count','Module');
  const mods = String(st.modules||'');
  put('counts', mods ? '<div class="mods">' + mods.split('').map(m => {
      const n = perModule[m]||0;
      return '<div class="mod'+(n?' on':'')+'"><b>'+esc(m)+'</b><span>'+n+'</span></div>';
    }).join('') + '</div>' : '<div class="empty">keine Module</div>');
}

async function renderDstarpeer(st){
  const lk = await get('/api/links');
  const links = lk.links || [];
  let sp = {peers:[]};
  try { sp = await get('/api/status_peers'); } catch(e) {}
  const byIp = new Map((sp.peers||[]).map(p => [p.address, p]));

  /* Je Peer eine Zeile, die Module gesammelt in einer Reihe. */
  const byPeer = new Map();
  for (const l of links) {
    const key = (l.peer||'') + '|' + (l.host||'');
    let g = byPeer.get(key);
    if (!g) {
      g = { peer:l.peer, host:l.host, mods:[], rx:0, tx:0, seen:-1 };
      byPeer.set(key, g);
    }
    g.mods.push(l);
    g.rx += Number(l.rx||0);
    g.tx += Number(l.tx||0);
    if (l.seen !== undefined && l.seen !== null && l.seen >= 0)
      g.seen = (g.seen < 0) ? l.seen : Math.min(g.seen, l.seen);
  }
  const peers = Array.from(byPeer.values())
    .sort((a,b)=> String(a.peer).localeCompare(String(b.peer)));
  put('status', kv([
    ['Programm', (st.program||'dstarconnector')+' '+(st.version||'')],
    ['Build', st.build||'-'], ['Uptime', uptime(st.uptime)],
    ['Rufzeichen', st.reflector||'-'],
    ['Peerliste', st.interlink||'-'],
    ['Links', (st.links_up??0)+' / '+(st.links??0)+' verbunden'],
    ['Peer-Meldung', (st.peer_tx===undefined ? '-' :
        (st.peer_tx+' raus \u00b7 '+(st.peer_rx??0)+' rein' +
         (st.peer_answer!==undefined ? ' \u00b7 '+st.peer_answer+' best\u00e4tigt' : '')))],
    ['Frames rein', st.rx_frames??'-'], ['Frames raus', st.tx_frames??'-'],
    ['Verbinden', st.connects??'-'], ['verworfen', st.bad??'-']]));
  show('s-ifaces',false);show('s-routes',false);show('s-users',false);
  show('s-events',false);show('s-count',false);show('s-send',false);
  show('s-peers',true); setHeading('s-peers','Peers');
  /* Reflektorliste wie in den oeffentlichen Verzeichnissen. */
  let rl = {reflectors:[]};
  try {
    const rr = await fetch('reflectors.php', {cache:'no-store'});
    if (rr.ok) rl = await rr.json();
  } catch(e) {}
  const all = rl.reflectors || [];
  const upCount = all.filter(r=>r.status==='up').length;
  show('s-events',true);
  setHeading('s-events','Reflektoren '+(all.length? '('+upCount+' online / '+all.length+' gesamt)':''));
  put('events', all.length ? table([
    ['Reflektor', r=>esc(r.name||'-')],
    ['Land', r=>esc(r.country||'-')],
    ['Status', r=> (r.status==='up'
        ? '<span class="dot ok"></span>online'
        : '<span class="dot bad"></span>offline')],
    ['zuletzt', r=> (r.seen===undefined||r.seen<0) ? '-' : uptime(r.seen)],
    ['Kommentar', r=>esc(r.comment||'')],
  ], all) : '<p class="muted">Liste konnte nicht geladen werden.</p>');
  put('peers', table([
    ['Peer', g=>esc(g.peer||'-')],
    ['Host', g=>esc(g.host||'-')],
    ['Module', g=>g.mods.map(m=>'<span class="mb '+(m.connected?'ok':'bad')+'">'+esc(m.module)+'</span>').join('')],
    ['Status', g=>{
        const up = g.mods.filter(m=>m.connected).length;
        const cls = up === g.mods.length ? 'ok' : (up ? '' : 'bad');
        return '<span class="dot '+(cls||'warn')+'"></span>'+up+'/'+g.mods.length; }],
    ['rein', g=>esc(g.rx)],
    ['raus', g=>esc(g.tx)],
    ['zuletzt', g=>g.seen<0?'-':'vor '+uptime(g.seen)]], peers));
}


async function renderDstarbridge(st){
  let mods = {modules:[]};
  try { mods = await get('/api/modules'); } catch(e) {}
  put('status', kv([
    ['Programm', (st.program||'dstardmrbridge')+' '+(st.version||'')],
    ['Build', st.build||'-'], ['Uptime', uptime(st.uptime)],
    ['Router', st.router||'-'],
    ['Kennungen', st.callsigns??'-'],
    ['eigene Kennung', st.own_id||'-'],
    ['D-Star nach DMR', st.ds_to_dmr??'-'],
    ['DMR nach D-Star', st.dmr_to_ds??'-'],
    ['Kopfrahmen', (st.ds_header??0)+' / '+(st.dmr_header??0)],
    ['verworfen', st.bad??'-']]));
  show('s-ifaces',false);show('s-routes',false);show('s-users',false);
  show('s-events',false);show('s-count',false);show('s-send',false);
  show('s-peers',true); setHeading('s-peers','Zuordnung Modul auf Talkgroup');
  put('peers', table([
    ['Modul', m=>esc(m.module)],
    ['Talkgroup', m=>esc(m.tg)],
    ['Sprecher', m=>esc(m.caller||'-')],
    ['zuletzt', m=>(m.seen===undefined||m.seen<0)?'-':'vor '+uptime(m.seen)]],
    mods.modules||[]));
}

async function renderWinlink(st){
  if (!st) st = await get('/api/status');
  put('status', kv([
    ['Programm', (st.program||'winlinkserver')+' '+(st.version||'')],
    ['Build', st.build||'-'],
    ['Uptime', uptime(st.uptime)],
    ['Rufzeichen', st.call||'-'],
    ['Router-Verbindung', st.router_connected ? 'verbunden' : 'getrennt'],
    ['Presence', (st.presence??0)+' aktiv'+(st.presence_ttl ? ' (TTL '+Math.round(st.presence_ttl/60)+' min)' : '')],
    ['AXUDP', st.axudp ? ('Port '+st.axport+(st.axsessions ? ' \u00b7 '+st.axsessions+' Link(e)' : '')) : 'aus']]));
  show('s-ifaces',false);show('s-peers',false);show('s-routes',false);
  show('s-heard',false);show('s-send',false);show('s-events',false);

  let msgs = [], calls = [];
  try { const m = await get('/api/messages'); msgs = Array.isArray(m) ? m : (m.messages||[]); } catch(e) {}
  try { const a = await get('/api/presence'); calls = Array.isArray(a) ? a : (a.presence||[]); } catch(e) {}

  show('s-msg',true); setHeading('s-msg','Nachrichten im Spool ('+msgs.length+')');
  put('msg', table([
    ['MID', m=>'<code>'+esc(m.mid)+'</code>'],
    ['Von', m=>esc(m.from||'-')],
    ['An', m=>esc(m.to||'-')],
    ['Betreff', m=>esc(m.subject||'-')],
    ['Gr\u00f6\u00dfe', m=>esc(m.size??'-')],
    ['Alter', m=>m.ago!==undefined ? uptime(m.ago) : '-']], msgs));

  show('s-users',true); setHeading('s-users','Aktive Calls (Presence)');
  put('users', table([
    ['Call', a=>'<b>'+esc(a.call||'-')+'</b>'],
    ['Nachrichten', a=>esc(a.messages??0)],
    ['Letzte Aktivität', a=>a.age!==undefined ? uptime(a.age) : '-']], calls));

  show('s-count',true);
  put('counts', kv([
    ['gespeichert', st.stored??0],
    ['weitergeleitet', st.forwarded??0],
    ['empfangen', st.received??0],
    ['gel\u00f6scht', st.deleted??0],
    ['Chunks', st.chunks??0],
    ['Heartbeats', st.heartbeat??0],
    ['Ank\u00fcndigungen', st.announces??0],
    ['verworfen', st.bad??0]]));
}

async function tick(){
  try{
    const st = await get('/api/status');
    document.getElementById('s-events').className = '';
    show('s-heard',false);show('s-msg',false);
    { const pe=document.getElementById('s-peers'); if (pe) { pe.classList.remove('full'); pe.classList.remove('span2'); }
      const us=document.getElementById('s-users'); if (us) us.style.order=''; }
    let kind = kindHint;
    if (kind === 'auto') {
      kind = ('hostname' in st) ? 'router'
           : (st.service === 'udphub' ? 'udphub'
           : st.service === 'dapnetserver' ? 'dapnet'
           : st.program === 'dstarsserver' ? 'dstar'
           : st.program === 'dstarconnector' ? 'dstarpeer'
           : st.program === 'dstardmrbridge' ? 'dstarbridge'
           : st.program === 'dmrinterlink' ? 'dmrlink'
           : st.service === 'aprsserver' ? 'aprs'
           : st.program === 'aprsax25bridge' ? 'aprsax25'
           : st.program === 'winlinkserver' ? 'winlink' : 'mmdvm');
    }
    const badge = document.getElementById('kindbadge');
    if (badge) {
      badge.textContent = KIND_LABELS[kind] || kind;
      badge.className = 'badge ' + (KIND_LABELS[kind] ? kind : 'auto');
    }
    document.title = (KIND_LABELS[kind] || kind) + ' \u00b7 ' + server;
    const buildNote = st.build ? ' \u00b7 ' + st.build : '';
    if (kind === 'router') {
      document.getElementById('title').textContent = st.hostname || server;
      document.getElementById('hdr').textContent = 'Router-ID '+st.router_id_hex+' \u00b7 up '+uptime(st.uptime)+buildNote;
      await renderRouter();
    } else if (kind === 'udphub') {
      document.getElementById('title').textContent = server;
      document.getElementById('hdr').textContent = 'udphub \u00b7 up '+uptime(st.uptime)+' \u00b7 '+(st.users??0)+' Funker'+buildNote;
      await renderUdphub();
    } else if (kind === 'dapnet') {
      document.getElementById('title').textContent = server;
      document.getElementById('hdr').textContent = 'dapnetserver \u00b7 up '+uptime(st.uptime)+' \u00b7 '+(st.gateways??0)+' Gateways'+buildNote;
      await renderDapnet();
    } else if (kind === 'connector') {
      document.getElementById('title').textContent = st.program || server;
      const up = st.upstream_connected ?? st.dapnet_connected ?? st.master_connected ?? st.broker_connected;
      document.getElementById('hdr').textContent = (st.program||'connector')+' \u00b7 up '+uptime(st.uptime)+' \u00b7 Verbindung '+(up?'ok':'getrennt')+buildNote;
      await renderConnector(st);
    } else if (kind === 'mqtt') {
      document.getElementById('title').textContent = server;
      document.getElementById('hdr').textContent = 'mqttserver \u00b7 up '+uptime(st.uptime)+' \u00b7 '+(st.clients??0)+' Clients \u00b7 '+(st.subscriptions??0)+' Abos \u00b7 Router '+(st.router_connected?'verbunden':'getrennt')+buildNote;
      await renderMqtt();
    } else if (kind === 'dstar') {
      document.getElementById('title').textContent = st.reflector || server;
      document.getElementById('hdr').textContent = 'dstarsserver \u00b7 up '+uptime(st.uptime)
        + ' \u00b7 ' + (st.clients??0) + ' Clients' + buildNote;
      await renderDstar(st);
    } else if (kind === 'dstarbridge') {
      document.getElementById('title').textContent = 'D-Star/DMR-Bruecke';
      document.getElementById('hdr').textContent = 'dstardmrbridge \u00b7 up '+uptime(st.uptime)
        + ' \u00b7 ' + (st.ds_to_dmr??0) + ' nach DMR, ' + (st.dmr_to_ds??0) + ' nach D-Star' + buildNote;
      await renderDstarbridge(st);
    } else if (kind === 'dstarpeer') {
      document.getElementById('title').textContent = st.reflector || server;
      document.getElementById('hdr').textContent = 'dstarconnector \u00b7 up '+uptime(st.uptime)
        + ' \u00b7 Links ' + (st.links_up??0) + '/' + (st.links??0) + buildNote;
      await renderDstarpeer(st);
    } else if (kind === 'dmrlink') {
      document.getElementById('title').textContent = st.program || server;
      document.getElementById('hdr').textContent = 'dmrinterlink \u00b7 up '+uptime(st.uptime)
        + ' \u00b7 Master ' + (st.master||'-') + buildNote;
      await renderDmrlink();
    } else if (kind === 'aprs') {
      document.getElementById('title').textContent = server;
      document.getElementById('hdr').textContent = 'aprsserver \u00b7 up '+uptime(st.uptime)+' \u00b7 '+(st.clients??0)+' Clients'+buildNote;
      await renderAprs();
    } else if (kind === 'aprsax25' || st.program === 'aprsax25bridge') {
      document.getElementById('title').textContent = server;
      document.getElementById('hdr').textContent = 'aprsax25bridge \u00b7 up '+uptime(st.uptime)
        + ' \u00b7 '+(st.rx_frames??0)+' Rahmen'+buildNote;
      await renderAprsAx25();    } else if (kind === 'map' || st.program === 'map') {
      document.getElementById('title').textContent = server;
      document.getElementById('hdr').textContent = 'map \u00b7 up '+uptime(st.uptime)
        + ' \u00b7 '+(st.nodes??0)+' Knoten'+buildNote;
      await renderMap();
    } else if (kind === 'ais' || st.program === 'aisbridge') {
      document.getElementById('title').textContent = server;
      document.getElementById('hdr').textContent = 'aisbridge \u00b7 up '+uptime(st.uptime)
        + ' \u00b7 '+(st.sent??0)+' Objekte'+buildNote;
      await renderAis();
    } else if (kind === 'winlink' || st.program === 'winlinkserver') {
      document.getElementById('title').textContent = st.call || server;
      document.getElementById('hdr').textContent = 'winlinkserver \u00b7 up '+uptime(st.uptime)
        + ' \u00b7 '+(st.stored??0)+' Nachrichten'+buildNote;
      await renderWinlink(st);
    } else {
      document.getElementById('title').textContent = server;
      document.getElementById('hdr').textContent = (st.program||'')+' \u00b7 up '+uptime(st.uptime)+buildNote;
      await renderMmdvm();
    }
    document.getElementById('ts').textContent = new Date().toLocaleTimeString();
  } catch(e) {
    document.getElementById('hdr').innerHTML = '<span class="err">Fehler: '+esc(e.message)+'</span>';
  }
}
let refreshTimer = null;
function applyRefresh(sec){
  if (refreshTimer) { clearInterval(refreshTimer); refreshTimer = null; }
  if (sec > 0) refreshTimer = setInterval(tick, sec * 1000);
  try { localStorage.setItem('hamRefresh', String(sec)); } catch(e) {}
}
(function initRefresh(){
  const sel = document.getElementById('refreshsel');
  let saved = 0;
  try { saved = Number(localStorage.getItem('hamRefresh') || 0); } catch(e) {}
  if (![0,5,10,30,60,300].includes(saved)) saved = 0;
  if (sel) sel.value = String(saved);
  applyRefresh(saved);
})();
tick();
</script></body></html>
