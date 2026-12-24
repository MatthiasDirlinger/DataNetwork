<?php include("header.php"); ?>

<?php if (!empty($_GET['server'])): ?>
<section class="section" id="datanet">
  <?php require __DIR__ . '/datanet/core.php'; datanet_init(); datanet_render(); ?>
</section>
<?php else: ?>
<section class="hero">
  <p class="eyebrow">Krems an der Donau &middot; Egelsee &middot; JN78SK</p>
  <h1>CB-Funk &amp; Packet Radio<br>in &Ouml;sterreich</h1>
  <p class="lead">Packet Radio, APRS und Mailbox auf UKW &ndash; betrieben von AT3MUK. Von hier aus werden die Knoten KS0NOD, KS1NOD, HK3NOD und HU1NOD vernetzt.</p>
  <div class="hero-actions">
    <a class="btn btn-primary" href="https://cbaprs.at/" target="_blank" rel="noopener">CB-APRS &ouml;ffnen</a>
    <a class="btn btn-ghost" href="#dienste">Dienste ansehen</a>
  </div>
</section>

<section class="section" id="dienste">
  <div class="section-head">
    <h2>Dienste</h2>
    <p>Die zentralen Anlaufstellen im CB-Netz.</p>
  </div>
  <div class="grid grid-feature">
    <article class="card card-feature">
      <span class="tag">APRS</span>
      <h3>CB-APRS &Ouml;sterreich</h3>
      <p>Live-Karte mit allen Stationen, Positionsmeldungen und Tracks aus dem CB-APRS-Netz.</p>
      <a class="btn btn-primary" href="https://cbaprs.at/" target="_blank" rel="noopener">cbaprs.at</a>
    </article>
    <article class="card card-feature">
      <span class="tag">Node</span>
      <h3>KS0NOD</h3>
      <p>Der zentrale Packet-Radio-Knoten am Standort Krems-Egelsee: Linkstatus, MHeard und Systeminfo.</p>
      <a class="btn btn-primary" href="ks0nod.php">Knoten ansehen</a>
    </article>
    
  </div>
</section>

<section class="section" id="knoten">
  <div class="section-head">
    <h2>Knoten &amp; Systeme</h2>
    <p>UKW-Packet-Radio auf CH-24 CB.</p>
  </div>
  <div class="grid">
    <article class="card">
      <span class="tag">Node</span>
      <h3>KS1NOD</h3>
      <p>Krems-Egelsee &middot; X-NET 1.39</p>
      <a class="btn btn-ghost" href="ks1nod.php">Details</a>
    </article>
    <article class="card">
      <span class="tag">Node</span>
      <h3>HK3NOD</h3>
      <p>Hochkar (1800 m) &middot; X-NET 1.39</p>
      <a class="btn btn-ghost" href="hk3nod.php">Details</a>
    </article>
    <article class="card">
      <span class="tag">Node</span>
      <h3>HU1NOD</h3>
      <p>Hegyeshalom (Ungarn) &middot; X-NET 1.39</p>
      <a class="btn btn-ghost" href="hu1nod.php">Details</a>
    </article>
    <article class="card">
      <span class="tag">Mailbox</span>
      <h3>KS1BBS</h3>
      <p>Packet-Radio-Mailbox &middot; OpenBCM</p>
      <a class="btn btn-ghost" href="http://ks1bbs.packetradio.at" target="_blank" rel="noopener">&ouml;ffnen</a>
    </article>
    <article class="card">
      <span class="tag">Chat</span>
      <h3>IRC</h3>
      <p>Chat rund um Packet Radio &amp; CB-Funk.</p>
      <a class="btn btn-ghost" href="http://irc.dirlinger.at" target="_blank" rel="noopener">&ouml;ffnen</a>
    </article>
  </div>
</section>

<section class="section" id="zugang">
  <div class="section-head">
    <h2>Zugang</h2>
  </div>
  <div class="grid grid-2">
    <div class="panel">
      <h3>AX.25 &uuml;ber UDP</h3>
      <p class="mono-big">194.59.177.64 : 93</p>
      <p>Automatischer AX.25-UDP-Zugang mit Linkanbindung an KS0NOD.</p>
    </div>
    <div class="panel">
      <h3>Einstieg ins Netz</h3>
      <p>Flexnet32 und Paxon installieren und selbst am Packet Radio teilnehmen.</p>
      <a class="btn btn-ghost" href="anleitung1.php">Zur Anleitung</a>
    </div>
  </div>
</section>
<?php endif; ?>
<?php include("footer.php"); ?>
