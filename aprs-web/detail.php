<?php
header("Content-Type: text/html; charset=UTF-8");

function h($s)
{
    return htmlspecialchars((string)$s, ENT_QUOTES, "UTF-8");
}

$vl_datetime = time() - 86400;
$station = isset($_GET['station']) ? trim($_GET['station']) : '';
$pdo = null;
try {
    $pdo = new PDO('mysql:host=127.0.0.1;dbname=aprs;charset=utf8mb4', 'aprs', 'aprsgate', [
        PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION,
        PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
    ]);
} catch (Exception $e) {
    $pdo = null;
}

$st = false;
$hist = array();
$last_packet = '';
if ($pdo && $station !== '') {
    /* Objektnamen sind in der DB auf 9 Zeichen mit Leerzeichen aufgefuellt,
       im Popup-Link steht der getrimmte Name - beide Varianten probieren. */
    $candidates = array($station);
    if (strlen($station) < 9) {
        $candidates[] = str_pad($station, 9, ' ');
    }
    $marks = implode(',', array_fill(0, count($candidates), '?'));
    $q = $pdo->prepare("SELECT name,last_seen,lat,lon,symbolgroup,symbol,course,speed,comment
                        FROM stations WHERE name IN ($marks) ORDER BY last_seen DESC LIMIT 1");
    $q->execute($candidates);
    $st = $q->fetch();
    $q->closeCursor();
    $st_name = $st ? $st['name'] : $station;
    $qh = $pdo->prepare("SELECT ts,lat,lon,course,speed,comment,raw_line
                         FROM station_history
                         WHERE name = ? AND ts >= ? AND lat IS NOT NULL AND lon IS NOT NULL
                         ORDER BY ts DESC LIMIT 2000");
    $qh->execute([$st_name, $vl_datetime]);
    $hist = array_reverse($qh->fetchAll());
    if (!$hist) {
        foreach ($candidates as $cand) {
            $qh->execute([$cand, $vl_datetime]);
            $tmp = $qh->fetchAll();
            if (count($tmp) > 0) {
                $hist = array_reverse($tmp);
                break;
            }
        }
    }
    $qp = $pdo->prepare("SELECT raw_line FROM station_history
                         WHERE name = ? AND raw_line IS NOT NULL AND raw_line <> ''
                         ORDER BY ts DESC LIMIT 1");
    $packet_names = array_unique(array_merge(array($st_name), $candidates));
    foreach ($packet_names as $cand) {
        $qp->execute([$cand]);
        $rp = $qp->fetch();
        if ($rp && trim((string)$rp['raw_line']) !== '') {
            $last_packet = (string)$rp['raw_line'];
            break;
        }
    }
}

$title = $station !== '' ? 'Station ' . $station : 'Station';
$icon = "img/aprs/pri/0.png";
$last_lat = null;
$last_lon = null;

if ($st) {
    $sg = (string)($st['symbolgroup'] ?? '');
    $sym = (string)($st['symbol'] ?? '');
    $grp = ($sg === "\\") ? "alt" : "pri";
    $icon = "img/aprs/" . $grp . "/" . ($sym !== "" ? (ord($sym) - 33) : 0) . ".png";
    if ($st['lat'] !== null && $st['lon'] !== null) {
        $last_lat = (float)$st['lat'];
        $last_lon = (float)$st['lon'];
    }
}
if ($last_lat === null && count($hist) > 0) {
    $last = $hist[count($hist) - 1];
    $last_lat = (float)$last['lat'];
    $last_lon = (float)$last['lon'];
}

$pts = array();
foreach ($hist as $row) {
    $pts[] = array((float)$row['lon'], (float)$row['lat']);
}
$js_pts = json_encode($pts);
$js_last = ($last_lat !== null && $last_lon !== null) ? json_encode(array($last_lon, $last_lat)) : "null";
$js_icon = json_encode($icon);
?>
<!DOCTYPE html>
<html lang="de">
<head>
<meta charset="UTF-8" />
<title>APRS Austria - <?php echo h($title); ?></title>
<link rel="stylesheet" type="text/css" href="map.css" />
<style type="text/css">
html, body { overflow: auto; height: auto; }
body { padding: 12px; }
h1 { font-size: 1.25em; margin: 0 0 8px 0; }
h2 { font-size: 1.0em; margin: 16px 0 6px 0; }
table.attr { border-collapse: collapse; margin-bottom: 10px; }
table.attr td { padding: 3px 10px 3px 0; font-size: 0.9em; border-bottom: 1px solid #ddd; vertical-align: top; }
table.attr td.k { color: #555; white-space: nowrap; }
table.attr td.pkt, table.hist td.pkt { font-family: monospace; font-size: 0.85em; word-break: break-all; }
#map { height: 460px; width: 100%; border: 1px solid #bbb; margin-bottom: 8px; }
table.hist { border-collapse: collapse; font-size: 0.8em; }
table.hist th, table.hist td { padding: 2px 8px; border-bottom: 1px solid #e0e0e0; text-align: left; }
table.hist th { background: #eaeaea; }
.back { margin-bottom: 10px; font-size: 0.9em; }
.note { color: #666; font-size: 0.85em; }
</style>
<script type="text/javascript" src="openlayers/OpenLayers.js"></script>
<script type="text/javascript" src="openlayers/OpenStreetMap.js"></script>
<script type="text/javascript">OpenLayers.ImgPath = "img/";</script>
<script type="text/javascript">
var TRACK_PTS = <?php echo $js_pts; ?>;
var LAST_PT = <?php echo $js_last; ?>;
var ICON = <?php echo $js_icon; ?>;
var map;

function drawmap() {
    OpenLayers.Lang.setCode('de');
    map = new OpenLayers.Map('map', {
        projection: new OpenLayers.Projection("EPSG:900913"),
        displayProjection: new OpenLayers.Projection("EPSG:4326"),
        controls: [
            new OpenLayers.Control.Navigation(),
            new OpenLayers.Control.LayerSwitcher(),
            new OpenLayers.Control.PanZoomBar()],
        maxExtent: new OpenLayers.Bounds(-20037508.34, -20037508.34, 20037508.34, 20037508.34),
        numZoomLevels: 18,
        maxResolution: 156543,
        units: 'meters'
    });
    var layer_mapnik = new OpenLayers.Layer.OSM.Mapnik("Mapnik");
    map.addLayer(layer_mapnik);
    var proj4326 = new OpenLayers.Projection("EPSG:4326");
    var projMap = map.getProjectionObject();

    var pts = [];
    for (var i = 0; i < TRACK_PTS.length; i++) {
        var p = new OpenLayers.Geometry.Point(TRACK_PTS[i][0], TRACK_PTS[i][1]);
        p.transform(proj4326, projMap);
        pts.push(p);
    }
    var trackLayer = new OpenLayers.Layer.Vector("Track");
    map.addLayer(trackLayer);
    if (pts.length > 1) {
        var line = new OpenLayers.Geometry.LineString(pts);
        trackLayer.addFeatures([new OpenLayers.Feature.Vector(line, null, {
            strokeColor: "#0000FF", strokeOpacity: 1, strokeWidth: 3
        })]);
    }
    var center = null;
    if (LAST_PT) {
        var lp = new OpenLayers.Geometry.Point(LAST_PT[0], LAST_PT[1]);
        lp.transform(proj4326, projMap);
        trackLayer.addFeatures([new OpenLayers.Feature.Vector(lp, null, {
            externalGraphic: ICON, graphicWidth: 20, graphicHeight: 19, graphicOpacity: 1
        })]);
        center = new OpenLayers.LonLat(LAST_PT[0], LAST_PT[1]).transform(proj4326, projMap);
    }
    if (center) {
        map.setCenter(center, 11);
    } else {
        center = new OpenLayers.LonLat(13.078784, 47.802087).transform(proj4326, projMap);
        map.setCenter(center, 8);
    }
}
</script>
</head>
<body onload="drawmap();">
<div class="back"><a href="index.php">&laquo; zurück zur Karte</a></div>
<h1>APRS Austria &ndash; <?php echo h($title); ?></h1>

<?php if ($station === ''): ?>
<p>Kein Stationsname angegeben (<code>detail.php?station=RUFLISTE</code>).</p>
<?php elseif (!$st && count($hist) == 0): ?>
<p>Station <strong><?php echo h($station); ?></strong> ist nicht (mehr) in der Datenbank vorhanden.</p>
<?php else: ?>
<?php if ($st) { ?>
<table class="attr">
<tr><td class="k">Rufzeichen</td><td><strong><?php echo h($st['name']); ?></strong></td></tr>
<tr><td class="k">Letzte Meldung</td><td><?php echo h(date("d.m.Y H:i:s", (int)$st['last_seen'])); ?></td></tr>
<tr><td class="k">Position</td><td><?php echo h($st['lat'] !== null ? sprintf("%.6f", (float)$st['lat']) : "-"); ?> / <?php echo h($st['lon'] !== null ? sprintf("%.6f", (float)$st['lon']) : "-"); ?></td></tr>
<tr><td class="k">Symbol</td><td><img src="<?php echo h($icon); ?>" width="20" height="19" alt="" /> <?php echo h((string)($st['symbolgroup'] ?? '') . (string)($st['symbol'] ?? '')); ?></td></tr>
<tr><td class="k">Kurs / Speed</td><td><?php echo h((int)($st['course'] ?? 0)); ?>° / <?php echo h((int)($st['speed'] ?? 0)); ?> km/h</td></tr>
<tr><td class="k">Paket</td><td class="pkt"><?php echo h($last_packet); ?></td></tr>
</table>
<?php } ?>
<?php endif; ?>

<h2>Karte (letzte 24 Stunden)</h2>
<div id="map"></div>
<p class="note">Blauer Zug = Track der letzten 24 Stunden, Symbol = letzte bekannte Position. <?php echo count($hist); ?> Punkte.</p>

<?php if (count($hist) > 0): ?>
<h2>Letzte Positionen</h2>
<table class="hist">
<tr><th>Zeit</th><th>Lat</th><th>Lon</th><th>Kurs</th><th>Speed</th><th>Paket</th></tr>
<?php
$shown = array_slice(array_reverse($hist), 0, 50);
foreach ($shown as $row) {
    echo "<tr><td>" . h(date("d.m.Y H:i:s", (int)$row['ts'])) . "</td>" .
         "<td>" . h(sprintf("%.6f", (float)$row['lat'])) . "</td>" .
         "<td>" . h(sprintf("%.6f", (float)$row['lon'])) . "</td>" .
         "<td>" . h((int)$row['course']) . "</td>" .
         "<td>" . h((int)$row['speed']) . "</td>" .
         "<td class=\"pkt\">" . h((string)($row['raw_line'] ?? '')) . "</td></tr>";
}
?>
</table>
<?php endif; ?>

</body>
</html>
