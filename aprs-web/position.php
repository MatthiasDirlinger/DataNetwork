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
    $vl_filter = "\n                         AND ((symbolgroup = '/' AND symbol = 'O') OR (symbolgroup = '\\\\' AND symbol = 'o'))";
}

function jsonescape($vl_text)
{
    $vl_text = preg_replace('/[^A-Za-z0-9\-(){}.: ]/', '', $vl_text);
    $vl_text = str_replace("\\", "\\\\", $vl_text);
    $vl_text = str_replace("\"", "\\\"", $vl_text);
    return trim($vl_text);
}

try {
    $pdo = new PDO('mysql:host=127.0.0.1;dbname=aprs;charset=utf8mb4', 'aprs', 'aprsgate', [
        PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION,
        PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
    ]);
} catch (Exception $e) {
    error_log("APRS DB: " . $e->getMessage());
    http_response_code(500);
    exit;
}

echo '{"type": "FeatureCollection", "features": [' . "\r\n";
$vl_counter = 0;
$stmt = $pdo->prepare("SELECT name,last_seen,lat,lon,symbolgroup,symbol,course,speed,comment
                       FROM stations
                       WHERE last_seen >= ? AND lat IS NOT NULL AND lon IS NOT NULL" . $vl_filter . "
                       ORDER BY name");
$stmt->execute([$vl_datetime]);
while ($vl_line = $stmt->fetch()) {
    if ($vl_counter > 0)
        echo ",";

    $course = (int)$vl_line['course'];
    $speed = (int)$vl_line['speed'];
    if ($speed > 0) {
        $vl_mobile = "True";
    } else {
        $vl_mobile = "False";
        $course = 0;
        $speed = 0;
    }
    $sg = (string)($vl_line['symbolgroup'] ?? '');
    $symbol = (string)($vl_line['symbol'] ?? '');
    $vl_icongroup = ($sg === "\\") ? "alt" : "pri";
    $vl_icon = ($symbol !== "") ? (ord($symbol) - 33) : 0;

    $vl_text = '{
        "geometry": {
                "type": "Point", "coordinates": [' . (float)$vl_line['lon'] . ',' . (float)$vl_line['lat'] . ']
        },
        "type": "Feature", "properties": {
                "comment": "' . jsonescape((string)($vl_line['comment'] ?? '')) . '",
                "course": ' . $course . ',
                "name": "' . jsonescape((string)$vl_line['name']) . '",
                "time": "' . date("D M j H:i:s Y", (int)$vl_line['last_seen']) . '",
                "status": "",
                "image": "img/aprs/' . $vl_icongroup . '/' . $vl_icon . '.png",
                "speed": ' . $speed . ',
                "altitude": -1,
                "isMobile": "' . $vl_mobile . '"
        }
}';
    echo $vl_text;
    $vl_counter++;
}
echo "\r\n]}";
?>