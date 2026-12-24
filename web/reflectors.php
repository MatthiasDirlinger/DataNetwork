<?php
/* reflectors.php - Reflektorliste direkt aus der Registry (xlxapi).
 * Quelle: api.php?do=GetReflectorList - dieselbe, die auch die Dashboards nutzen.
 * Status wird aus 'lastcontact' abgeleitet (online, wenn juenger als 15 Minuten). */
header('Content-Type: application/json; charset=utf-8');

$cacheDir = '/var/cache/xlx030';
$cache = (is_dir($cacheDir) && is_writable($cacheDir))
       ? $cacheDir . '/reflectors.json'
       : sys_get_temp_dir() . '/xlx_reflectors.json';
$ttl = 300;
if (is_file($cache) && (time() - filemtime($cache)) < $ttl) {
    readfile($cache);
    exit;
}

$ctx = stream_context_create(['http' => ['timeout' => 12,
    'user_agent' => 'xlx030-dashboard/1.0']]);
$xml = @file_get_contents('http://xlxapi.rlx.lu/api.php?do=GetReflectorList', false, $ctx);
if ($xml === false || strpos($xml, 'XLX') === false) {
    if (is_file($cache)) { readfile($cache); exit; }
    echo json_encode(['error' => 'Registry nicht erreichbar', 'reflectors' => []]);
    exit;
}

$out = [];
if (preg_match_all('~<reflector>(.*?)</reflector>~s', $xml, $items)) {
    $now = time();
    foreach ($items[1] as $it) {
        $g = function ($tag) use ($it) {
            if (preg_match('~<' . $tag . '>(.*?)</' . $tag . '>~s', $it, $m))
                return trim($m[1]);
            return '';
        };
        $name = $g('name');
        if ($name === '') continue;
        $last = (int)$g('lastcontact');
        $out[] = [
            'name'      => $name,
            'ip'        => $g('ip'),
            'url'       => $g('dashboardurl'),
            'country'   => $g('country'),
            'comment'   => $g('comment'),
            'uptime'    => (int)$g('uptime'),
            'lastcontact'=> $last,
            'seen'      => $last ? max(0, $now - $last) : -1,
            'status'    => ($last && ($now - $last) <= 2100) ? 'up' : 'down',
        ];
    }
}

$json = json_encode(['count' => count($out), 'reflectors' => $out],
                    JSON_UNESCAPED_UNICODE | JSON_UNESCAPED_SLASHES);
@file_put_contents($cache, $json);
echo $json;
