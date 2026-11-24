# Smart Room Temperature Monitor and Alert System

Team 29, UCI CS147 Fall 2026. The project measures room temperature and suggests what to do when it gets above 28 °C. The upper green button confirms the resident has checked that the air outside is cooler. Confirmation expires after 30 minutes. The dashboard shows the current reading, advice, connection status and temperature history.

## Wire the kit

Power the ESP32 DevKit V1 over 5 V USB. Connect the sensor, display, button and LED to a common ground.

| Part | Connection |
| --- | --- |
| BMP280 | 3.3 V, GND, SDA on GPIO 21 and SCL on GPIO 22. Firmware expects I2C address 0x76. |
| SSD1306 SPI OLED | 3.3 V, GND, SCK on GPIO 18, MOSI on GPIO 23, CS on GPIO 5, DC on GPIO 16 and RST on GPIO 17. |
| Green button | GPIO 32 to GND. Firmware enables the internal pullup. |
| Red LED | GPIO 2 through a current limiting resistor to the LED anode. LED cathode to GND. |

## Build and upload

1. Open this folder in VS Code with PlatformIO installed.
2. Connect the ESP32 with a USB data cable. Run `pio run` to build and `pio run -t upload` to upload, or use the Build and Upload buttons in PlatformIO.
3. Open Serial Monitor at 115200 baud with LF line endings. On a new board, enter the 2.4 GHz network name and password, EMQX broker host, and MQTT device username and password as prompted. Type `PROVISION` to change them on an existing board. Keep passwords out of Git and use distinct device and dashboard logins.
4. Check `STATUS` in Serial Monitor. The OLED shows the temperature and connection state. Turn off the monitor before uploading again.

The ESP32 publishes to `iot/T29/room/telemetry` every 30 seconds with QoS 0. The retained `iot/T29/room/status` topic carries online status and the broker's offline Last Will with QoS 1. The board checks the broker certificate and synchronizes its clock before connecting. ESP MQTT handles keepalives and reconnects in a background task.

## Reproduce the dashboard

Install Node-RED and the `@flowfuse/node-red-dashboard` palette module. Import
`nodered/flows.json`, then edit the EMQX Serverless broker node. Replace the
placeholder with your broker host, keep TLS verification enabled on port 8883,
enter the dashboard login locally and enable automatic connection on deploy.
Deploy the flow and open `http://localhost:1880/room-dashboard/room` on the
same machine. The flow appends `room-monitor-history.jsonl` in Node RED's
working directory. Keep the editor and dashboard bound to localhost for the
bench demo.

Warm the sensor gently above 28 °C to see the LED and fan advice. With the
reading still above 28 °C, press the upper green button to see the window advice.
Allow up to one publish interval to see the dashboard change.

## Run and summarize the 72-hour test

Confirm readings arrive at the actual test location, then write down the start
time and the planned end time 72 hours later. Keep USB power, 2.4 GHz Wi-Fi,
and Node-RED running. On the Mac, connect power and keep the lid open during the
run. Avoid using `PUB` or changing firmware during the recording window. Log
known outages with times. Save a copy of the log when the window ends.

Run the following from the PlatformIO project directory, using the actual
start and end timestamps including the time zone.

```sh
python3 tools/summarize_run.py PATH_TO_HISTORY START_ISO_TIME END_ISO_TIME
```

Expect 8,640 readings at one reading every 30 seconds. The script counts unique
boot ID and sequence pairs and reports receipt gaps and boot changes. A missing
reading can originate at the device, the network, or Node-RED. Use the outage
notes to explain what happened. Measure average current at the 5 V USB input
with a USB meter and compare it with the progress report's 79.5 mA prediction.
