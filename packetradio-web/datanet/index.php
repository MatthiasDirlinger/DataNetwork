<?php
/* datanet/index.php - Datanet-Frontend (eigene Seite).
 * Nutzt denselben Kern wie die Startseite von packetradio.at. */
require __DIR__ . '/core.php';
datanet_init();

/* Website-Huelle von packetradio.at, falls vorhanden (Zusatzfunktionen). */
if (datanet_site_header()) {
    echo '<section class="section" id="datanet">' . "\n";
    datanet_render();
    echo "</section>\n";
    datanet_site_footer();
    return;
}

/* Kein Website-Rahmen vorhanden: eigenes Dokument ausgeben. */
?><!DOCTYPE html>
<html lang="de"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>datanet &middot; <?= htmlspecialchars($GLOBALS['dn_current']) ?></title>
</head><body style="margin:0;background:#0b1020">
<?php datanet_render(); ?>
</body></html>
