<!DOCTYPE html PUBLIC "-//W3C//DTD XHTML 1.1//EN" "http://www.w3.org/TR/xhtml11/DTD/xhtml11.dtd">
<html xmlns="http://www.w3.org/1999/xhtml" xml:lang="de" lang="de-de">
<head>
<title>APRS Austria</title>
<meta http-equiv="content-type" content="text/html; charset=UTF-8" />
<meta http-equiv="content-script-type" content="text/javascript" />
<meta http-equiv="content-style-type" content="text/css" />
<meta http-equiv="content-language" content="de" />
<meta name="author" content="Thomas Heiles" />
<link rel="stylesheet" type="text/css" href="map.css"></link>
<style type="text/css">
#viewctrl {
    position: absolute;
    top: 10px;
    right: 10px;
    z-index: 10000;
    background: #ffffff;
    border: 1px solid #888;
    padding: 6px 10px;
    font-family: Verdana, Arial;
    font-size: 11px;
    line-height: 1.6em;
    color: #222;
    opacity: 0.92;
}
#viewctrl .vc-title { font-weight: bold; margin-bottom: 2px; }
#viewctrl label { display: block; cursor: pointer; white-space: nowrap; }
#viewctrl label.tracks { margin-top: 6px; }
#viewctrl a.vc-datanet { display: block; margin-top: 8px; padding: 4px 8px; background: #2a5d8f; color: #fff; text-align: center; text-decoration: none; border-radius: 3px; }
#viewctrl a.vc-datanet:hover { background: #1f466c; }
</style>
<script type="text/javascript" src="openlayers/OpenLayers.js"></script>
<script type="text/javascript" src="openlayers/OpenStreetMap.js"></script>
<script type="text/javascript">OpenLayers.ImgPath = "img/";</script>
<script type="text/javascript" src="map.js"></script>
 
<script type="text/javascript">
//<![CDATA[

var map;
var layer_mapnik;
var layer_tah;
var layer_markers;
var sondeLayer;
var sondeSelectControl;
var trackLayer;
var sondeTrackLayer;
var currentView = "pos";
var tracksOn = false;

function updateLayerVisibility() {
    if (currentView === "sonde") {
        aprsLayer.setVisibility(false);
        sondeLayer.setVisibility(true);
    } else {
        aprsLayer.setVisibility(true);
        sondeLayer.setVisibility(false);
    }
    if (trackLayer && sondeTrackLayer) {
        trackLayer.setVisibility(tracksOn && currentView === "pos");
        sondeTrackLayer.setVisibility(tracksOn && currentView === "sonde");
    }
}

function setViewMode(mode) {
    currentView = (mode === "sonde") ? "sonde" : "pos";
    updateLayerVisibility();
}

function setTracks(checked) {
    tracksOn = !!checked;
    updateLayerVisibility();
}

function drawmap() {
    OpenLayers.Lang.setCode('de');
    
    // Position und Zoomstufe der Karte
    var lon = 13.078784;
    var lat = 47.802087;
    var zoom = 8;

    map = new OpenLayers.Map('map', {
        projection: new OpenLayers.Projection("EPSG:900913"),
        displayProjection: new OpenLayers.Projection("EPSG:4326"),
        controls: [
            new OpenLayers.Control.Navigation(),
            new OpenLayers.Control.PanZoomBar()],
        maxExtent:
            new OpenLayers.Bounds(-20037508.34,-20037508.34,
                                    20037508.34, 20037508.34),
        numZoomLevels: 18,
        maxResolution: 156543,
        units: 'meters'
    });

    layer_mapnik = new OpenLayers.Layer.OSM.Mapnik("Mapnik");
    layer_markers = new OpenLayers.Layer.Markers("Address", { projection: new OpenLayers.Projection("EPSG:4326"), 
    	                                          visibility: true, displayInLayerSwitcher: false });

    map.addLayers([layer_mapnik, layer_markers]);
    jumpTo(lon, lat, zoom);
 
    var aprsStyle = new OpenLayers.Style({
                externalGraphic: "${image}",
                graphicWidth: "${imageX}",
                graphicHeight: "${imageY}",
                graphicOpacity: 1,
                cursor: "pointer",
                label: "${name}",
                fontSize: "10px",
                fontFamily: "Verdana",
                fontWeight: "bold",
                labelAlign: "${labelAlign}",
                labelXOffset: "${labelOffset}",
          },
          {
            context: {
                image: function(feature) {
                  return (feature.cluster) ? "img/cluster.png" : feature.attributes.image;
                },
                imageX: function(feature) {
                  return (feature.cluster) ? 35 : 20;
                },
                imageY: function(feature) {
                  return (feature.cluster) ? 34 : 19;
                },
                        name: function(feature) {
                      return (feature.cluster) ? feature.attributes.count : feature.attributes.name;
                    },
                labelOffset: function(feature) {
                      return (feature.cluster) ? 0 : 10;
                    },
                    labelAlign: function(feature) {
                      return (feature.cluster) ? "cm" : "lm";
                    }
            }
          }
        );
        var sm = new OpenLayers.StyleMap({'default': aprsStyle, 'select': aprsStyle});
        aprsLayer = new OpenLayers.Layer.Vector("Positions", {
                    styleMap: sm,
                    projection: new OpenLayers.Projection("EPSG:4326"),
                    strategies: [
                        new OpenLayers.Strategy.BBOX({resFactor: 1.0}),
                        new OpenLayers.Strategy.Cluster({distance: 5, threshold: 2}),
                        new OpenLayers.Strategy.Refresh({interval:30000})],
                    protocol: new OpenLayers.Protocol.HTTP({
                        url: "position.php",
                        format: new OpenLayers.Format.GeoJSON()
                    })
        });
        map.addLayer(aprsLayer);

        // Radiosonden-Tracks (blaue Linien, sichtbar wenn Radiosonden aktiv)
        var trackStyle = new OpenLayers.Style({
                'strokeColor': '#0000FF',
                'strokeOpacity': 1,
                'strokeWidth': 3
        });
        var trackStyleMap = new OpenLayers.StyleMap({'default': trackStyle, 'select': trackStyle});
        trackLayer = new OpenLayers.Layer.Vector("Radiosonden-Tracks", {
                styleMap: trackStyleMap,
                visibility: false,
                displayInLayerSwitcher: false,
                projection: new OpenLayers.Projection("EPSG:4326"),
                strategies: [
                        new OpenLayers.Strategy.Fixed(),
                        new OpenLayers.Strategy.Refresh({interval: 30000})],
                protocol: new OpenLayers.Protocol.HTTP({
                        url: "track.php",
                        format: new OpenLayers.Format.GeoJSON()
                })
        });
        map.addLayer(trackLayer);

        sondeTrackLayer = new OpenLayers.Layer.Vector("Sonden-Tracks", {
                styleMap: trackStyleMap,
                visibility: false,
                displayInLayerSwitcher: false,
                projection: new OpenLayers.Projection("EPSG:4326"),
                strategies: [
                        new OpenLayers.Strategy.Fixed(),
                        new OpenLayers.Strategy.Refresh({interval: 30000})],
                protocol: new OpenLayers.Protocol.HTTP({
                        url: "track.php?sonde=1",
                        format: new OpenLayers.Format.GeoJSON()
                })
        });
        map.addLayer(sondeTrackLayer);

        // Radiosonden-Layer (nur Sonden; blendet die Positions-Ebene aus)
        sondeLayer = new OpenLayers.Layer.Vector("Radiosonden", {
                    styleMap: sm,
                    visibility: false,
                    projection: new OpenLayers.Projection("EPSG:4326"),
                    strategies: [
                        new OpenLayers.Strategy.BBOX({resFactor: 1.0}),
                        new OpenLayers.Strategy.Cluster({distance: 5, threshold: 2}),
                        new OpenLayers.Strategy.Refresh({interval:30000})],
                    protocol: new OpenLayers.Protocol.HTTP({
                        url: "position.php?sonde=1",
                        format: new OpenLayers.Format.GeoJSON()
                    })
        });
        map.addLayer(sondeLayer);

        // interact with APRS layer
        selectControl = new OpenLayers.Control.SelectFeature(aprsLayer, {
                onSelect: onAPRSSelect,
        onUnselect: onAPRSUnselect});
        map.addControl(selectControl);
        selectControl.activate();

        sondeSelectControl = new OpenLayers.Control.SelectFeature(sondeLayer, {
                onSelect: onAPRSSelect,
                onUnselect: onAPRSUnselect});
        map.addControl(sondeSelectControl);
        sondeSelectControl.activate();

/*

        var trackStyleMap =  new OpenLayers.StyleMap({'default': trackStyle,'select': trackStyle});
        var trackLayer = new OpenLayers.Layer.Vector("Tracks", {
                styleMap: trackStyleMap,
                projection: new OpenLayers.Projection("EPSG:4326"),
                strategies: [
                        new OpenLayers.Strategy.Fixed(),
                        new OpenLayers.Strategy.Refresh({interval:30000})],
                protocol: new OpenLayers.Protocol.HTTP({
                        url: "track.php",
                        format: new OpenLayers.Format.GeoJSON()
                })
        });
        map.addLayer(trackLayer);
*/
}

//]]>
    </script>

  </head>
  <body onload="drawmap();">
  <div id="map">
  </div>
  <div id="viewctrl">
    <div class="vc-title">Ansicht</div>
    <label><input type="radio" name="viewmode" value="pos" checked="checked" onchange="setViewMode('pos');" /> Positionen</label>
    <label><input type="radio" name="viewmode" value="sonde" onchange="setViewMode('sonde');" /> Radiosonden</label>
    <label class="tracks"><input type="checkbox" id="showtracks" onchange="setTracks(this.checked);" /> Tracks anzeigen</label>
    <a class="vc-datanet" href="https://packetradio.at/" target="_blank" rel="noopener">Packetradio.at öffnen</a>
  </div>
  <div id="osm">© <a href="http://www.openstreetmap.org">OpenStreetMap</a>
     und <a href="http://www.openstreetmap.org/copyright">Mitwirkende</a>,
     <a href="http://creativecommons.org/licenses/by-sa/2.0/deed.de">CC-BY-SA</a>
   </div>

  
</body>
</html>

