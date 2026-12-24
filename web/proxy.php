<?php
declare(strict_types=1);
/*
 * proxy.php - holt die JSON-APIs der Module serverseitig ab.
 *
 * Die Clients (Browser) haben keinen Zugriff auf die API-Ports, deshalb
 * laeuft jeder Aufruf ueber diesen Proxy:
 *   proxy.php?server=OE3XVR&path=%2Fapi%2Fstatus
 * Erlaubt sind nur konfigurierte Server und Pfade unter /api/.
 */

$cfg = require __DIR__ . '/config.php';
$servers = $cfg['servers'] ?? [];
$timeout = (int)($cfg['timeout'] ?? 5);

$server = $_GET['server'] ?? '';
$path   = $_GET['path'] ?? '';

$send = static function (int $code, string $body): void {
    http_response_code($code);
    header('Content-Type: application/json; charset=utf-8');
    header('Cache-Control: no-store');
    echo $body;
    exit;
};

if (!isset($servers[$server]))
    $send(400, json_encode(['error' => 'unknown server']));
$allowed = (strncmp($path, '/api/', 5) === 0) || ($path === '/metrics');
if (!$allowed || strpos($path, '..') !== false)
    $send(400, json_encode(['error' => 'bad path']));

$base = rtrim((string)$servers[$server]['base'], '/');
$url  = $base . $path;
$method = $_SERVER['REQUEST_METHOD'] ?? 'GET';
$ctype = $_SERVER['CONTENT_TYPE'] ?? '';
$body = ($method === 'POST') ? file_get_contents('php://input') : null;

$headers = ['Accept: application/json'];
if ($ctype !== '')
    $headers[] = 'Content-Type: ' . $ctype;

if (function_exists('curl_init')) {
    $ch = curl_init($url);
    curl_setopt_array($ch, [
        CURLOPT_RETURNTRANSFER => true,
        CURLOPT_CONNECTTIMEOUT => $timeout,
        CURLOPT_TIMEOUT        => $timeout,
        CURLOPT_CUSTOMREQUEST  => $method,
        CURLOPT_HTTPHEADER     => $headers,
        CURLOPT_FOLLOWLOCATION => false,
    ]);
    if ($body !== null && $body !== '')
        curl_setopt($ch, CURLOPT_POSTFIELDS, $body);
    $data = curl_exec($ch);
    $code = (int)curl_getinfo($ch, CURLINFO_RESPONSE_CODE);
    $err  = curl_error($ch);
    curl_close($ch);
    if ($data === false)
        $send(502, json_encode(['error' => 'upstream unreachable: ' . $err]));
    $send($code > 0 ? $code : 502, (string)$data);
}

$opts = ['method' => $method, 'timeout' => $timeout,
         'header' => implode("\r\n", $headers), 'ignore_errors' => true];
if ($body !== null && $body !== '')
    $opts['content'] = $body;
$ctx = stream_context_create(['http' => $opts]);
$data = @file_get_contents($url, false, $ctx);
if ($data === false)
    $send(502, json_encode(['error' => 'upstream unreachable']));

$code = 200;
if (isset($http_response_header[0]) &&
    preg_match('#HTTP/\S+\s+(\d{3})#', $http_response_header[0], $m))
    $code = (int)$m[1];
$send($code, (string)$data);