# PS5 Download Manager

A payload for jailbroken PS5 consoles that downloads files from a link straight to the console's storage, using several connections at once to go faster. A small file manager on the same page lets you pick folders, move, copy, paste and delete.

Status: in development. There is no release yet.

## How it will work

1. Send `PS5-Download-Manager.elf` to the PS5 with your payload loader and start it.
2. Open the page from the tile in the Media tab, or go to `http://<PS5_IP>:8130` on your phone or PC. The page on the PS5 shows a QR code that opens it on your phone, where pasting a link is easier. Both screens show the progress.
3. Paste a link, pick a folder, press Download.
4. Use the file manager to move the file where it belongs.

Direct HTTP and HTTPS links work, including file hosts whose download link you get in the browser (solve the captcha on your phone or PC, then paste the direct link). Torrents, Mega and links that need a login do not.

A download can be paused, resumed after a restart of the payload, given a new link when the old one expires, or cancelled. Cancelling deletes what was downloaded.

## Working on the page without a PS5

```bash
python tools/mock_server.py
```

Then open `http://127.0.0.1:8130`. The API is fake: downloads move by themselves and the files live in memory.

## Licence

GPL-3.0. See `LICENSE`.
