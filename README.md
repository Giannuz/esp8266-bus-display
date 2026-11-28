# esp8266-bus-display

Firmware for **NodeMCU ESP8266** to show on LCD display 16×2 I²C the the next arriving bus.

The device periodically queries an HTTP API, can provide audible alerts for imminent arrivals, and integrates with **MQTT** and **Home Assistant** through MQTT Discovery.

![](assets/2026-11-28-17-47-16-image.png)

### Features

- Displays the next bus line, destination, and minutes until arrival.

- Optional filter for a single bus line, or display of all lines.

- Configurable data refresh interval.

- Automatic LCD backlight control based on a night-time schedule, with manual ON/OFF override.

- Configurable buzzer schedule, weekdays-only option, and arrival-time threshold.

- Time synchronization via NTP, with fallback to the time returned by the API.

- MQTT-based configuration with persistent settings stored in LittleFS.

- Automatic Home Assistant entity creation through MQTT Discovery.

![](assets/2026-11-28-17-52-01-image.png)

### hardware

| Component                   | Connection                                 |
| --------------------------- | ------------------------------------------ |
| NodeMCU ESP8266             | Main board                                 |
| 16×2 LCD with I²C interface | SDA → D2 / GPIO4; SCL → D1 / GPIO5         |
| Active buzzer               | Signal → D5 / GPIO14                       |
| I²C LCD                     | Address configured in the firmware: `0x3F` |

If your LCD module uses a different address, change `LiquidCrystal_I2C lcd(0x3F, 16, 2)` in the firmware.

### Configuration

```cpp
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

const char* MQTT_HOST = "mqtt.example.local";
const uint16_t MQTT_PORT = 1883;
const char* MQTT_USER = "";
const char* MQTT_PASS = "";

const char* API_PATH = "/api/arrivals?stop=";
```

Also set the initial values in the `SETTINGS MODIFIABLE THROUGH MQTT` section:

```cpp
String apiHost = "api.example.local:1873";
String stopId = "STOP_ID";
String lineFilter = "";
```

The firmware builds the request URL as follows:

```
http://<apiHost>/api/arrivals?stop=<stopId>
```

The API response must be JSON and contain `current_time` and `arrivals`. Each item in `arrivals` must provide the fields `Linea`, `Prev`, and `Destinazione`. `Prev` must begin with a numeric value representing minutes; items with non-numeric values are ignored.

```json
{
  "current_time": "2026-11-28T07:20:00+01:00",
  "arrivals": [
    {
      "Linea": "17",
      "Prev": "3",
      "Destinazione": "City Centre"
    }
  ]
}
```

### libraries

- `ESP8266WiFi`
- `ESP8266HTTPClient`
- `WiFiClient`
- `MQTT` by Joel Gaehwiler (256dpi)
- `Wire`
- `LittleFS`
- `LiquidCrystal_I2C`
- `ArduinoJson` version 7
