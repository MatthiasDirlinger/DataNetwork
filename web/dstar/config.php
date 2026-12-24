<?php
// Konfiguration des D-Star-Frontends
return [
    'title' => 'XLX030',
    'timeout' => 3,
    'sources' => [
        'server' => [
            'base' => 'http://185.230.132.103:8033',
            'label' => 'D-Star-Server',
        ],
        'connector' => [
            'base' => 'http://185.230.132.103:8133',
            'label' => 'Peering',
        ],
        'router' => [
            'base' => 'http://185.230.132.103:8001',
            'label' => 'Router',
        ],
    ],
];
