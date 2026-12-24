<?php
/* Navigation inkl. Datanet-Serverauswahl (Serverliste aus datanet/config.php) */
$dnServers = [];
$dnFile = __DIR__ . '/datanet/config.php';
if (is_file($dnFile)) {
    $dnCfg = @include $dnFile;
    if (is_array($dnCfg) && !empty($dnCfg['servers'])) { $dnServers = $dnCfg['servers']; }
}
$dnCurrent = isset($_GET['server']) ? (string)$_GET['server'] : '';
?>
<a class="nav-link" href="/index.php">Start</a>
<a class="nav-link" href="/ks0nod.php">KS0NOD</a>
<a class="nav-link" href="/ks1nod.php">KS1NOD</a>
<a class="nav-link" href="/hk3nod.php">HK3NOD</a>
<a class="nav-link" href="/hu1nod.php">HU1NOD</a>
<a class="nav-link" href="http://ks1bbs.packetradio.at" target="_blank" rel="noopener">KS1BBS</a>
<a class="nav-link" href="http://irc.dirlinger.at" target="_blank" rel="noopener">Chat</a>
<a class="nav-link" href="/links.php">Links</a>
<a class="nav-link" href="/impressum.php">Impressum</a>
<?php if ($dnServers): ?>
<form class="nav-server" method="get" action="/index.php">
  <select name="server" aria-label="Datanet-Server ausw&auml;hlen" title="Datanet-Server ausw&auml;hlen"
          onchange="location.href=(/\/datanet\//.test(location.pathname)?'./':'/')+'index.php?server='+encodeURIComponent(this.value)+'#datanet'">
    <option value="" disabled<?= $dnCurrent === '' ? ' selected' : '' ?>>Datanet &hellip;</option>
    <?php
      $children = [];
      foreach ($dnServers as $name => $info) {
          $parent = $info['parent'] ?? '';
          $children[$parent === '' ? "\0root" : $parent][] = $name;
      }
      $emit = function ($parent, $depth) use (&$emit, $children, $dnCurrent) {
          foreach ($children[$parent] ?? [] as $name) {
              echo '<option value="' . htmlspecialchars($name) . '"'
                 . ($name === $dnCurrent ? ' selected' : '') . '>'
                 . str_repeat('&nbsp;&nbsp;', $depth) . ($depth ? '&#8627; ' : '')
                 . htmlspecialchars($name) . '</option>' . "\n";
              $emit($name, $depth + 1);
          }
      };
      $emit("\0root", 0);
    ?>
  </select>
</form>
<?php endif; ?>
