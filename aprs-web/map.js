function jumpTo(lon, lat, zoom) {
    var x = Lon2Merc(lon);
    var y = Lat2Merc(lat);
    map.setCenter(new OpenLayers.LonLat(x, y), zoom);
    return false;
}

function Lon2Merc(lon) {
    return 20037508.34 * lon / 180;
}

function Lat2Merc(lat) {
    var PI = 3.14159265358979323846;
    lat = Math.log(Math.tan( (90 + lat) * PI / 360)) / (PI / 180);
    return 20037508.34 * lat / 180;
}

function addMarker(layer, lon, lat, popupContentHTML) {

    var ll = new OpenLayers.LonLat(Lon2Merc(lon), Lat2Merc(lat));
    var feature = new OpenLayers.Feature(layer, ll); 
    feature.closeBox = true;
    feature.popupClass = OpenLayers.Class(OpenLayers.Popup.FramedCloud, {minSize: new OpenLayers.Size(300, 180) } );
    feature.data.popupContentHTML = popupContentHTML;
    feature.data.overflow = "hidden";
            
    var marker = new OpenLayers.Marker(ll);
    marker.feature = feature;

    var markerClick = function(evt) {
        if (this.popup == null) {
            this.popup = this.createPopup(this.closeBox);
            map.addPopup(this.popup);
            this.popup.show();
        } else {
            this.popup.toggle();
        }
        OpenLayers.Event.stop(evt);
    };
    marker.events.register("mousedown", feature, markerClick);

    layer.addMarker(marker);
    map.addPopup(feature.createPopup(feature.closeBox));
}

function getCycleTileURL(bounds) {
   var res = this.map.getResolution();
   var x = Math.round((bounds.left - this.maxExtent.left) / (res * this.tileSize.w));
   var y = Math.round((this.maxExtent.top - bounds.top) / (res * this.tileSize.h));
   var z = this.map.getZoom();
   var limit = Math.pow(2, z);

   if (y < 0 || y >= limit)
   {
     return null;
   }
   else
   {
     x = ((x % limit) + limit) % limit;

     return this.url + z + "/" + x + "/" + y + "." + this.type;
   }
}

function onPopupClose(evt) {
        // 'this' is the popup.
        var feature = this.feature;
        if (feature.layer) { // The feature is not destroyed
            if (typeof sondeSelectControl !== "undefined" && sondeSelectControl && feature.layer === sondeLayer) {
                sondeSelectControl.unselect(feature);
            } else {
                selectControl.unselect(feature);
            }
        } else { // After "moveend" or "refresh" events on POIs layer all
                 //     features have been destroyed by the Strategy.BBOX
            this.destroy();
        }
}


function onAPRSSelect(feature) {
        //feature = evt.feature;
        var cpa = "";
        if (feature.cluster) {
                html = "<div class=\"titleArea\">"+
                "<span class=\"titleName\">Multiple APRS Stations</span></div>"+
                "<p class=\"time\">"+feature.cluster.length+" APRS Stations found at this location.</p>";

            html += "<ul class=\"aprslist\">";
            for (i=0;i<feature.cluster.length;i++) {
                html += "<li><img src=\""+feature.cluster[i].attributes.image+"\" /><span><a href=\"#\" onclick=\"selectAPRS('"+feature.cluster[i].attributes.name+"')\">"+feature.cluster[i].attributes.name+"</a></span></li>"
            }
                html += "</ul>";
                popup = new OpenLayers.Popup.FramedCloud("featurePopup",
                             feature.geometry.getBounds().getCenterLonLat(),
                             new OpenLayers.Size(100,100),
                             html,
                             null, true, onPopupClose);
        } else {
                if (feature.attributes.isMobile == "True") {
                        cpa = "<strong>Course:</strong> "+feature.attributes.course+"° <strong>Speed:</strong> "+feature.attributes.speed+"km/h ";
                        if (feature.attributes.altitude != -1) {
                                cpa = cpa+"<strong>Altitude:</strong> "+feature.attributes.altitude+"m";
                        }

                } else if (feature.attributes.altitude != -1) {
                        cpa = "<strong>Altitude:</strong> "+feature.attributes.altitude+"m";
                }
                popup = new OpenLayers.Popup.FramedCloud("featurePopup",
                             feature.geometry.getBounds().getCenterLonLat(),
                             new OpenLayers.Size(100,100),
                             "<div class=\"titleArea\"><img src=\""+feature.attributes.image+"\" />"+
                             "<span class=\"titleName\"><a target=\"_blank\" href=\"detail.php?station="+feature.attributes.name+"\">"+feature.attributes.name+"</a></span></div>"+
                             "<p class=\"time\">"+feature.attributes.time+"</p>"+
                             "<p class=\"cpa\">"+cpa+"</p>"+
                             "<p class=\"comment\" title=\"Comment\">"+feature.attributes.comment+"</p>"+
                             "<p class=\"status\" title=\"Status Report\">"+feature.attributes.status+"</p>",
                             null, true, onPopupClose);
        }

        feature.popup = popup;
        popup.feature = feature;
        map.addPopup(popup, true);
}

function onAPRSUnselect(feature) {
        //feature = evt.feature;
        if (feature.popup) {
            popup.feature = null;
            map.removePopup(feature.popup);
            feature.popup.destroy();
            feature.popup = null;
        }
}

function selectAPRS(name) {
        var layers = [aprsLayer];
        if (typeof sondeLayer !== "undefined" && sondeLayer) {
                layers.push(sondeLayer);
        }
        for (var k = 0; k < layers.length; k++) {
                var lay = layers[k];
                for(var i=0; i<lay.features.length; i++) {
                        if(lay.features[i].cluster) {
                                for(var j=0; j<lay.features[i].cluster.length; j++) {
                                        if (lay.features[i].cluster[j].attributes.name == name) {
                                                onAPRSSelect(lay.features[i].cluster[j]);
                                        }
                                }
                        }
                        if (lay.features[i].attributes.name == name) {
                                onAPRSSelect(lay.features[i]);
                        }
                }
        }
}
