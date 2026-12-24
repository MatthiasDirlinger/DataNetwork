# mqttserver

MQTT-Broker (Konventionen aus dem MQTT-Protokoll Typ 16) mit optionaler
Anbindung an den datarouter: Topics/Filter werden als DRTR Typ 16
ausgetauscht (Broadcast-dst_id 0 = Muster), Client-Verbindungen werden mit
Login (--user/--pass) angeboten.

- Port: 1883 (--port), Web-API: 8016 (--api)
- Optionen: --router <host:port>, --user/--pass, --announce <topic>,
  --udp/--tcp, --verbose
- Build: make
