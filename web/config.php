<?php
// Konfiguration des Webfrontends
// Baum: Router (kind=router) sind oberste Ebene, alle Dienste haengen per
// 'parent' darunter. Mehr als zwei Ebenen werden nicht verwendet.
return [
    'servers' => [
        // ---- Netzuebersicht (map-Dienst auf OE3XVR) -----------------
        'NETZ' => [
            'base' => 'http://44.143.70.5:8004',
            'kind' => 'map',
            'note' => 'map OE3XVR - Netzuebersicht',
        ],

        // ---- OE3XSA -------------------------------------------------
        'OE3XSA' => [
            'base' => 'http://44.143.78.7:8001',
            'kind' => 'router',
            'note' => 'datarouter OE3XSA',
        ],
        'OE3XSA-APRS' => [
            'base' => 'http://44.143.78.7:8010',
            'kind' => 'aprs',
            'parent' => 'OE3XSA',
            'note' => 'aprsserver OE3XSA',
        ],
        'OE3XSA-APRS-AX25' => [
            'base' => 'http://44.143.78.7:8118',
            'kind' => 'aprsax25',
            'parent' => 'OE3XSA-APRS',
            'note' => 'aprsax25bridge OE3XSA',
        ],
        'OE3XSA-MQTT' => [
            'base' => 'http://44.143.78.7:8016',
            'kind' => 'mqtt',
            'parent' => 'OE3XSA',
            'note' => 'mqttserver OE3XSA',
        ],
        'OE3XSA-udphub' => [
            'base' => 'http://44.143.78.7:8008',
            'kind' => 'udphub',
            'parent' => 'OE3XSA',
            'note' => 'udphub OE3XSA',
        ],

        // ---- OE3XVR -------------------------------------------------
        'OE3XVR' => [
            'base' => 'http://44.143.70.5:8001',
            'kind' => 'router',
            'note' => 'datarouter OE3XVR',
        ],
        'OE3XVR-APRS' => [
            'base' => 'http://44.143.70.5:8010',
            'kind' => 'aprs',
            'parent' => 'OE3XVR',
            'note' => 'aprsserver OE3XVR',
        ],
        'OE3XVR-APRS-CONN' => [
            'base' => 'http://44.143.70.5:8110',
            'kind' => 'connector',
            'parent' => 'OE3XVR-APRS',
            'note' => 'aprsconnector OE3XVR',
        ],
        'OE3XVR-AX25' => [
            'base' => 'http://44.143.70.5:8118',
            'kind' => 'aprsax25',
            'parent' => 'OE3XVR-APRS',
            'note' => 'aprsax25bridge OE3XVR',
        ],
        'OE3XVR-AIS' => [
            'base' => 'http://44.143.70.5:8119',
            'kind' => 'ais',
            'parent' => 'OE3XVR',
            'note' => 'aisbridge OE3XVR',
        ],
        'OE3XVR-DAPNET' => [
            'base' => 'http://44.143.70.5:8009',
            'kind' => 'dapnet',
            'parent' => 'OE3XVR',
            'note' => 'dapnetserver OE3XVR',
        ],
        'OE3XVR-DAPNET-CONN' => [
            'base' => 'http://44.143.70.5:8109',
            'kind' => 'connector',
            'parent' => 'OE3XVR-DAPNET',
            'note' => 'dapnetconnector OE3XVR',
        ],
        'OE3XVR-DMR' => [
            'base' => 'http://44.143.70.5:8032',
            'kind' => 'mmdvm',
            'parent' => 'OE3XVR',
            'note' => 'mmdvmserver OE3XVR',
        ],
        'OE3XVR-DMR-LINK' => [
            'base' => 'http://44.143.70.5:8031',
            'kind' => 'dmrlink',
            'parent' => 'OE3XVR-DMR',
            'note' => 'dmrinterlink OE3XVR',
        ],
        'OE3XVR-MQTT' => [
            'base' => 'http://44.143.70.5:8016',
            'kind' => 'mqtt',
            'parent' => 'OE3XVR',
            'note' => 'mqttserver OE3XVR',
        ],
        'OE3XVR-MQTT-CONN' => [
            'base' => 'http://44.143.70.5:8116',
            'kind' => 'connector',
            'parent' => 'OE3XVR-MQTT',
            'note' => 'mqttconnector OE3XVR',
        ],
        'OE3XVR-udphub' => [
            'base' => 'http://44.143.70.5:8008',
            'kind' => 'udphub',
            'parent' => 'OE3XVR',
            'note' => 'udphub OE3XVR',
        ],

        // ---- KS0NOD -------------------------------------------------
        'KS0NOD' => [
            'base' => 'http://10.123.106.101:8001',
            'kind' => 'router',
            'note' => 'datarouter KS0NOD',
        ],
        'KS0NOD-APRS' => [
            'base' => 'http://10.123.106.101:8010',
            'kind' => 'aprs',
            'parent' => 'KS0NOD',
            'note' => 'aprsserver KS0NOD',
        ],
        'KS0NOD-APRS-AX25' => [
            'base' => 'http://10.123.106.101:8118',
            'kind' => 'aprsax25',
            'parent' => 'KS0NOD-APRS',
            'note' => 'aprsax25bridge KS0NOD',
        ],
        'KS0NOD-udphub' => [
            'base' => 'http://10.123.106.101:8008',
            'kind' => 'udphub',
            'parent' => 'KS0NOD',
            'note' => 'udphub KS0NOD',
        ],

        // ---- Winlinkserver (B2F-Gateway, DRTR Typ 11) ----------------
        'OE3XVR-WINLINK' => [
            'base' => 'http://44.143.70.5:8011',
            'kind' => 'winlink',
            'parent' => 'OE3XVR',
            'note' => 'winlinkserver OE3XKV (OE3XVR)',
        ],

        // ---- XLX030 -------------------------------------------------
        'XLX030-ROUTER' => [
            'base' => 'http://185.230.132.103:8001',
            'kind' => 'router',
            'note' => 'datarouter XLX030',
        ],
        'XLX030-DSTAR' => [
            'base' => 'http://185.230.132.103:8033',
            'kind' => 'dstar',
            'parent' => 'XLX030-ROUTER',
            'note' => 'dstarsserver XLX030',
        ],
        'XLX030-PEER' => [
            'base' => 'http://185.230.132.103:8133',
            'kind' => 'dstarpeer',
            'parent' => 'XLX030-DSTAR',
            'note' => 'dstarconnector XLX030',
        ],
    ],

    'timeout' => 4,
];
