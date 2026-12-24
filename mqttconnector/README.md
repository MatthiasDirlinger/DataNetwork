# mqttconnector

Bruecke zwischen MQTT-Broker und datarouter: abonniert Topics beim Broker
(--subscribe) und schickt sie als DRTR Typ 16 in den Router; Typ-16-Pakete
aus dem Router werden auf dem Broker veroeffentlicht.

- Optionen: --broker <host:port> (127.0.0.1:1883), --client-id <id>,
  --user/--pass, --subscribe <topic> (mehrfach), --router <host:port>,
  --udp/--tcp, --api <port> (8116), --verbose
- Build: make
