# PS5 Capture Gallery

A payload for jailbroken PS5s that puts your screenshots and recordings on your phone. The console serves a small web app: open it in a browser, add it to your home screen and it behaves like an app.

<img src="docs/iphone.jpg" width="320" alt="The captures page on an iPhone, with filters at the top and thumbnails grouped by day">

- Browse everything with thumbnails, including HDR screenshots (`.jxr`) and WebM recordings
- Filter by type, game and date, and sort by date, size or game
- Convert WebM recordings to MP4 on the console, in full size, 1080p or 720p
- Download one capture or several
- Share straight to other apps from the phone's share sheet (optional setup, see below)

> **Status:** version 0.1.0 has been tested on a PS5 running firmware 12.70, with Safari on an iPhone, including the Share button after installing the certificate, and Chrome on a PC. If you use another firmware version, please report how it goes.

## Use it

1. Send `capture-gallery.elf` to your ELF loader, which usually listens on port 9021:

   ```sh
   nc -q0 <PS5 address> 9021 < capture-gallery.elf
   ```

2. The PS5 shows a notification with an address such as `http://192.168.1.50:8690`. Open it on any device on the same network.
3. On a phone, use Add to Home Screen from the browser's menu.

Load the payload again after each reboot. Loading it while it's running replaces the running copy.

Reserve the PS5's address in your router, because the home screen icon points at it.

### The Share button

Phones only let a web page open the share sheet, and only let it start offline, on a trusted HTTPS connection. No public certificate exists for an address in your home, so the console makes its own, which you can choose to trust once per phone. **Phone setup**, under Settings in the app, walks through it. Everything except sharing and offline launch works without it.

What you're trusting is a certificate authority created on your own console and marked as valid only for private network addresses, so it isn't meant to be able to vouch for a website. Before you install it, know that:

- **Its key is stored unencrypted** in `/data/capture-gallery/ca.key`. Anyone who can read the console's files, for example through an open FTP server, could copy it and impersonate local devices such as your router's login page to your phone.
- **It's downloaded over plain HTTP.** Someone already on your network could swap it for their own while you set it up, so only do this on a home network you trust, never on shared or public Wi-Fi.
- **It lasts 10 years.** Remove it when you stop using the app. On iPhone, go to Settings > General > VPN & Device Management. On Android, remove it from the user credentials in your security settings.

If you think the key was copied, remove the certificate from your phone and delete `ca.key` and `ca.bin` from that folder. The console makes a new certificate the next time the payload loads.

### Converting recordings

| Option | Result |
| --- | --- |
| Full size, 1080p, 720p | H.264 and AAC, which phones and social apps accept. Uses the console's CPU, so it's best done outside a game. |
| Instant | Same VP9 picture and Opus sound in an MP4 file. Lossless, but iPhone's Photos app and some other apps won't take it. |

HDR recordings and screenshots are mapped to standard colours. The originals are never changed and can always be downloaded.

Converted files are kept in `/data/capture-gallery/mp4` so that you can download them again without waiting. They are cleaned up automatically:

- An MP4 is deleted 24 hours after it was last converted, played or downloaded.
- If they take up more than 5 GB, the ones unused for longest go first. The newest one always stays, even if it's larger than the limit.

Both limits can be changed under **Settings**, the icon at the top of the app, and the time limit can be turned off. The clean up runs when the payload starts, every 10 minutes after that and around each conversion, so nothing is removed while the payload isn't running. It never touches your original captures.

You can also delete `/data/capture-gallery` yourself, though deleting `ca.key` and `ca.bin` means setting up the Share button again.

## Privacy

There is no login: anyone on your network can see and download your captures while the payload runs. Your captures can't be deleted or changed through it, though anyone can change the clean up settings. Nothing leaves your network. Don't forward its ports to the internet.

## Disclaimer

This is unofficial homebrew for consoles that are already jailbroken. It isn't affiliated with or endorsed by Sony. It comes with no warranty of any kind, and you run it at your own risk. The author takes no responsibility for anything that happens as a result of running it on your PS5 or installing its certificate on your devices, including data loss, damage, bans or security problems.

## Build

You need Linux, `clang`, `lld`, `make`, `nasm`, `pkg-config`, `python3`, `curl` and the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk).

```sh
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make deps       # downloads and builds FFmpeg, x264, Mbed TLS, zlib and jxrlib
make            # capture-gallery.elf
make send PS5_HOST=<PS5 address>
```

To work on it without a console, build the same server for your PC:

```sh
make deps-host host
tests/make_fixtures.sh                             # generated captures in test-media/
build/capture-gallery test-media test-data         # http://localhost:8690
make test
```

`tests/ui.js` drives the web app in Chrome through Playwright.

### Layout

| Path | What it does |
| --- | --- |
| `src/library.c` | Finds captures in `/user/av_contents` and reads game names |
| `src/image.c`, `src/jxr.c` | Thumbnails and browser friendly screenshots |
| `src/convert.c`, `src/jobs.c` | WebM to MP4 and its queue |
| `src/cleanup.c` | Removes old MP4s, and the settings for it |
| `src/tonemap.c` | HDR to SDR |
| `src/http.c`, `src/routes.c`, `src/tls.c` | The web server and its certificate |
| `src/platform.c` | Everything specific to the PS5 |
| `web/` | The web app, embedded in the ELF |

## Licence

GPL-3.0, see `LICENSE`. The ELF includes [FFmpeg](https://ffmpeg.org) and [x264](https://www.videolan.org/developers/x264.html) (GPL), [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) (Apache-2.0 or GPL), [zlib](https://zlib.net) and [jxrlib](https://github.com/4creators/jxrlib) (BSD). The SDK's own runtime is GPL-3.0 too. Versions, sources and notices are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
