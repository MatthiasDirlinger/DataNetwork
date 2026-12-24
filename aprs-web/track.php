<?php
header("Expires: Mon, 26 Jul 1990 05:00:00 GMT");
header("Last-Modified: " . gmdate("D, d M Y H:i:s") . " GMT");
header("Cache-Control: no-store, no-cache, must-revalidate");
header("Cache-Control: post-check=0, pre-check=0", false);
header("Pragma: no-cache");

$vl_datetime = time() - 86400;
$vl_sonde = isset($_GET['sonde']) && $_GET['sonde'] !== '' && $_GET['sonde'] !== '0';
$vl_filter = '';
if ($vl_sonde) {
    $vl_filter = "\n                      AND ((symbolgroup = '/' AND symbol = 'O') OR (symbolgroup = '\\\\' AND symbol = 'o'))";
}
try {
    $pdo = new PDO('mysql:host=127.0.0.1;dbname=aprs;charset=utf8mb4', 'aprs', 'aprsgate', [
        PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION,
        PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
    ]);
} catch (Exception $e) {
    http_response_code(500);
    exit;
}
echo '{"type": "FeatureCollection", "features": [' . "\r\n";
$q = $pdo->prepare("SELECT name FROM stations
                    WHERE last_seen >= ? AND lat IS NOT NULL AND lon IS NOT NULL" . $vl_filter . "
                    ORDER BY name");
$q->execute([$vl_datetime]);
$qh = $pdo->prepare("SELECT lat,lon FROM station_history
                     WHERE name = ? AND ts >= ? AND lat IS NOT NULL AND lon IS NOT NULL
                     ORDER BY ts");
$first = true;
while ($s = $q->fetch()) {
    $qh->execute([$s['name'], $vl_datetime]);
    $pts = [];
    $lastlon = null; $lastlat = null;
    $curl = null; $curlat = null;
    while ($p = $qh->fetch()) {
        $lon = (float)$p['lon']; $lat = (float)$p['lat'];
        $curl = $lon; $curlat = $lat;
        if ($lastlon === null || abs($lastlon - $lon) >= 0.01 || abs($lastlat - $lat) >= 0.01) {
            $pts[] = "[" . $lon . "," . $lat . "]";
            $lastlon = $lon; $lastlat = $lat;
        }
    }
    if ($curl !== null && $lastlon !== null && ($curl != $lastlon || $curlat != $lastlat)) {
        $pts[] = "[" . $curl . "," . $curlat . "]";
    }
    if (count($pts) < 2)
        continue;
    if (!$first)
        echo ",\r\n";
    $first = false;
    echo '{ "type": "Feature", "geometry": { "type": "LINESTRING", "coordinates": [' . implode(",", $pts) . '] }}';
}
echo "\r\n]}";
?>