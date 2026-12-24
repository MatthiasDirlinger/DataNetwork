<?php
declare(strict_types=1);
/*
 * dmrid.php - loest DMR-Kennungen in Rufzeichen auf.
 *
 *   dmrid.php?ids=2323045,232395   ->  {"2323045":"OE3XVR", ...}
 *
 * Die Datenbank liegt als dmrid.dat daneben (Format "id;call;"), wie sie
 * auch der D-Star-Connector benutzt. Es wird nur bis zum letzten Treffer
 * gelesen, danach abgebrochen.
 */
header('Content-Type: application/json; charset=utf-8');
header('Cache-Control: no-store');
header('Access-Control-Allow-Origin: *');

$ids = $_GET['ids'] ?? '';
$want = [];
foreach (explode(',', (string)$ids) as $id) {
    $id = (int)trim($id);
    if ($id > 0)
        $want[$id] = true;
}

$out = [];
if ($want) {
    $path = __DIR__ . '/dmrid.dat';
    $f = @fopen($path, 'r');
    if ($f) {
        while (($line = fgets($f)) !== false) {
            $p = strpos($line, ';');
            if ($p === false)
                continue;
            $id = (int)substr($line, 0, $p);
            if (!isset($want[$id]))
                continue;
            $rest = substr($line, $p + 1);
            $q = strpos($rest, ';');
            $call = trim($q === false ? $rest : substr($rest, 0, $q));
            if ($call !== '')
                $out[(string)$id] = $call;
            if (count($out) === count($want))
                break;
        }
        fclose($f);
    }
}
echo json_encode($out, JSON_UNESCAPED_UNICODE);
