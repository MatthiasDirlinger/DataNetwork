<?php
$servers = $GLOBALS['dn_servers'];
$current = $GLOBALS['dn_current'];
$kind = $GLOBALS['dn_kind'];
$kindLabels = $GLOBALS['dn_kindLabels'];
$badgeClass = $GLOBALS['dn_badgeClass'];
$badgeLabel = $GLOBALS['dn_badgeLabel'];
?>
<div id="dn" class="dn-dash">
<header>
  <h1><span class="badge <?= htmlspecialchars($badgeClass) ?>" id="kindbadge"><?= htmlspecialchars($badgeLabel) ?></span>
    <span id="title"><?= htmlspecialchars($current) ?></span></h1>
  <div class="sub" id="hdr">lade &hellip;</div>
  <div style="margin-left:auto;display:flex;gap:10px;align-items:center">
    <label style="font-size:12px;color:var(--muted)">Aktualisierung
      <select id="refreshsel" onchange="applyRefresh(Number(this.value))" title="Automatische Aktualisierung">
        <option value="0">Aus</option>
        <option value="5">5 s</option>
        <option value="10">10 s</option>
        <option value="30">30 s</option>
        <option value="60">60 s</option>
        <option value="300">5 min</option>
      </select>
    </label>
  <?php if (count($servers) > 1): ?>
  <form method="get">
    <select name="server" onchange="this.form.submit()">
      <?php
        /* Baum: Router als oberste Ebene, alles andere haengt darunter -
         * beliebig tief (Dienst unter APRS unter Router). */
        $children = [];
        foreach ($servers as $name => $info) {
            $parent = $info['parent'] ?? '';
            $children[$parent === '' ? "\0root" : $parent][] = $name;
        }
        $emit = function ($parent, $depth) use (&$emit, $children, $servers, $current) {
            foreach ($children[$parent] ?? [] as $name) {
                $info = $servers[$name];
                $indent = str_repeat('&nbsp;&nbsp;', $depth);
                $arrow  = $depth ? '&#8627;&nbsp;' : '';
                echo '<option value="' . htmlspecialchars($name) . '"'
                   . ($name === $current ? ' selected' : '') . '>'
                   . $indent . $arrow . htmlspecialchars($name) . '</option>' . "\n";
                $emit($name, $depth + 1);
            }
        };
        $emit("\0root", 0);
      ?>
    </select>
  </form>
  <?php endif; ?>
  </div>
</header>
<main>
  <section id="s-ifaces" class="full" hidden><h2>Interfaces &amp; Verbindungen</h2><div id="ifaces"></div></section>
  <section><h2>Status</h2><dl class="kv" id="status"><dt>lade</dt><dd>&hellip;</dd></dl></section>
  <section id="s-peers" hidden><h2>Peers</h2><div id="peers"></div></section>
  <section id="s-routes" class="wide" hidden><h2>Routen</h2><div id="routes"></div></section>
  <section id="s-users" hidden><h2>Funker online</h2><div id="users"></div></section>
  <section id="s-heard" class="full" hidden><h2>Gehörte Stationen</h2><div id="heard"></div></section>
  <section id="s-msg" class="full" hidden><h2>Nachrichtenrelay</h2><div id="msg"></div></section>
  <section id="s-count" hidden><h2>Z&auml;hler</h2><div id="counts"></div></section>
  <section id="s-events" hidden><h2>Letzte Ereignisse</h2><div id="events"></div></section>
  <section id="s-send" hidden><h2>Nachricht senden</h2><div id="dapsend"></div></section>
</main>
<footer>Aktualisierung alle 5 s &middot; API via Proxy: <span id="src"><?= htmlspecialchars($current) ?></span>
&middot; zuletzt <span id="ts">&ndash;</span></footer>
</div>
