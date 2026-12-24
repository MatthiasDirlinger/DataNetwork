<?php
// Konfiguration des Datanet-Frontends auf packetradio.at
// Nur CB-Dienste (CBAPRS, KS0NOD) - keine AFU-Dienste (OE3/OE1/OE2, XLX, D-Star, ...).
return [
    'servers' => [
        // ---- Map (Netzuebersicht, eigener Punkt) -------------------
        'CBAPRS-MAP' => [
            'base' => 'http://185.230.132.106:8004',
            'kind' => 'map',
            'note' => 'map cbaprs.at - Netzuebersicht',
        ],

        // ---- CBAPRS -----------------------------------------------
        'CBAPRS' => [
            'base' => 'http://185.230.132.106:8001',
            'kind' => 'router',
            'note' => 'datarouter CBAPRS',
        ],
        'CBAPRS-APRS' => [
            'base' => 'http://185.230.132.106:8010',
            'kind' => 'aprs',
            'parent' => 'CBAPRS',
            'note' => 'aprsserver CBAPRS',
        ],
        'CBAPRS-APRS-CONN' => [
            'base' => 'http://185.230.132.106:8110',
            'kind' => 'connector',
            'parent' => 'CBAPRS-APRS',
            'note' => 'aprsconnector CBAPRS',
        ],


        // ---- FreeDMR -----------------------------------------------
        'FREEDMR' => [
            'base' => 'http://185.230.132.104:8001',
            'kind' => 'router',
            'note' => 'datarouter FreeDMR',
        ],

        'FREEDMR-DMR' => [
            'base' => 'http://185.230.132.104:8032',
            'kind' => 'mmdvm',
            'parent' => 'FREEDMR',
            'note' => 'mmdvmserver FreeDMR',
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
    ],

    'timeout' => 4,
];
