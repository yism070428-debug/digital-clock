# ESP8266 Watch cloud dashboard

The dashboard is a responsive static page served by a Cloudflare Worker. The
Worker checks a device ID and PIN, then accesses Blynk Cloud using the device
auth token stored as a server-side secret. The ESP8266 does not need an inbound
port or public IP, so a browser on mobile data or another Wi-Fi can reach it.

## One-time setup

1. Configure Blynk and the device datastreams using
   [`include/BLYNK_SETUP.md`](../include/BLYNK_SETUP.md). Add integer datastreams
   V9 (mode, 0-2) and V10 (direction, 0-1).
2. Put the Blynk template ID and device auth token in the ignored local file
   `include/blynk_secrets.h`. Do not commit or share the token.
3. Change `DEVICE_ID` in `wrangler.toml` to a unique, hard-to-guess identifier.
   The same ID is entered on the web dashboard. Keep it different for each
   deployment/device.
4. Choose a private PIN. Use more than a short 4-digit PIN if practical; the
   Worker throttles repeated failed attempts per edge runtime, but this is not
   a substitute for a strong PIN or account-based authentication.

## Deploy to Cloudflare Workers

Install Node.js/npm if they are not already available, then run these commands
from this `web` directory:

```powershell
npx wrangler@latest login
npx wrangler@latest secret put BLYNK_AUTH_TOKEN
npx wrangler@latest secret put DASHBOARD_PIN
npx wrangler@latest deploy
```

Enter the Blynk device auth token and dashboard PIN when Wrangler prompts. Do
not put either value in `wrangler.toml`, `worker.js`, or `public/index.html`.
The deploy command prints an HTTPS `workers.dev` URL; open that URL on any
network and sign in with the configured device ID and PIN.

The `workers.dev` subdomain is selected by the Cloudflare account. To use a
custom domain, attach one to the deployed Worker in Cloudflare.

## Local preview

Copy `.dev.vars.example` to `.dev.vars`, replace the placeholder values, and
run:

```powershell
npx wrangler@latest dev
```

`.dev.vars` is ignored by Git. Never use a real device token in a shared or
untrusted computer. Remove the local file when it is no longer needed.

## Firmware requirements

The cloud dashboard requires firmware built from this project and uploaded to
the ESP8266. It reads V0-V7 and V9-V10 from Blynk and sends controls through
the Blynk HTTPS API. V9 and V10 are saved in EEPROM. The subway API key is
configured separately in the ignored `include/subway_config.h` file.

If the dashboard reports the device offline, verify that Blynk credentials are
valid, the firmware is uploaded, the ESP8266 has Internet access, and the
device appears online in Blynk Console.
