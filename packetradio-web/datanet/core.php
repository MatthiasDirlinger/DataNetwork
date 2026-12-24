<?php
/* datanet/core.php - gemeinsamer Kern des Datanet-Frontends.
 *
 * Wird von /datanet/index.php (eigene Seite) und von der packetradio.at-
 * Startseite (Einbau ohne iframe) verwendet.
 *
 *   require __DIR__ . '/datanet/core.php';
 *   datanet_init();      // config.php laden, Server bestimmen
 *   datanet_render();    // Assets + Inhalt + Skript ausgeben
 *
 * Zusatzfunktionen fuer die Seitenhuelle:
 *   datanet_site_header() / datanet_site_footer()
 * uebernehmen die header.php/footer.php der uebergeordneten Website
 * (packetradio.at) und liefern false, wenn es sie nicht gibt.
 */
declare(strict_types=1);

function datanet_init(): void
{
    static $done = false;
    if ($done) { return; }
    $done = true;

    $cfg = require __DIR__ . '/config.php';
    $servers = $cfg['servers'];
    $current = $_GET['server'] ?? array_key_first($servers);
    if (!isset($servers[$current])) { $current = array_key_first($servers); }
    $kind = $servers[$current]['kind'] ?? 'auto';
    $kindLabels = ['router' => 'Router', 'udphub' => 'udphub', 'dapnet' => 'DAPNET-Server',
                   'aprs' => 'APRS-Server', 'mmdvm' => 'MMDVM-Server', 'mqtt' => 'MQTT-Server',
                   'connector' => 'Connector', 'dmrlink' => 'DMR-Bruecke',
                   'ais' => 'AIS-Bruecke', 'map' => 'Netz', 'winlink' => 'Winlink-Server',
                   'dstar' => 'D-Star-Reflektor', 'dstarpeer' => 'D-Star-Peering',
                   'dstarbridge' => 'D-Star/DMR-Bruecke'];

    $GLOBALS['dn_cfg'] = $cfg;
    $GLOBALS['dn_servers'] = $servers;
    $GLOBALS['dn_current'] = $current;
    $GLOBALS['dn_kind'] = $kind;
    $GLOBALS['dn_kindLabels'] = $kindLabels;
    $GLOBALS['dn_badgeClass'] = $kindLabels[$kind] ?? 'auto';
    $GLOBALS['dn_badgeLabel'] = $kindLabels[$kind] ?? 'Auto';
}

function datanet_assets(): void
{
    require __DIR__ . '/part-assets.php';
}

function datanet_body(): void
{
    require __DIR__ . '/part-body.php';
}

function datanet_script(): void
{
    require __DIR__ . '/part-script.php';
}

function datanet_render(): void
{
    datanet_assets();
    datanet_body();
    datanet_script();
}

/* Zusatzfunktion: Kopfzeile der uebergeordneten Website (header.php). */
function datanet_site_header(): bool
{
    $file = dirname(__DIR__) . '/header.php';
    if (!is_file($file)) { return false; }
    include $file;
    return true;
}

/* Zusatzfunktion: Fusszeile der uebergeordneten Website (footer.php). */
function datanet_site_footer(): bool
{
    $file = dirname(__DIR__) . '/footer.php';
    if (!is_file($file)) { return false; }
    include $file;
    return true;
}
