# Blynk remote dashboard setup

1. In Blynk Console, create an ESP8266 Wi-Fi template and a device from it.
2. Create these datastreams in the template:

| Pin | Type | Range / purpose |
| --- | --- | --- |
| V0 | String | Current time |
| V1 | Double | Temperature (°C) |
| V2 | Double | Humidity (%) |
| V3 | Integer | Hourly chime: 0 off, 1 on |
| V4 | Integer | Custom alarm: 0 off, 1 on |
| V5 | Integer | Alarm hour: 0–23 |
| V6 | Integer | Alarm minute: 0–59 |
| V7 | Integer | Repeat: 0 daily, 1 once |
| V8 | Integer | Buzzer test button: send 1 |
| V9 | Integer | LCD mode: 0 clock, 1 subway, 2 automatic |
| V10 | Integer | Subway direction: 0 up, 1 down |

3. Add widgets to the Blynk web dashboard and bind them to the matching pins.
   Use switches for V3/V4, number inputs for V5/V6, a selector for V7, and a
   button that writes 1 to V8.
4. Copy the template ID and device auth token into `blynk_secrets.h`.
   That local file is ignored by Git; do not share or commit the auth token.
5. Build and upload the firmware. Blynk Console will show the device online
   when it has Internet access and the credentials are valid.

The external web dashboard uses the device token only from a Cloudflare Worker;
never paste the token into the browser or the `web/public` files. See
`../web/README.md` for deployment steps.
