# PS5 Download Manager

A payload for jailbroken PS5 consoles that downloads files from a link straight to the console's storage, using several connections at once to go faster. A small file manager on the same page lets you pick folders, move, copy, paste and delete.

Status: in development. There is no release yet.

## How it will work

1. Send `PS5-Download-Manager.elf` to the PS5 with your payload loader and start it.
2. Open the page from the tile in the Media tab, or go to `http://<PS5_IP>:8130` on your phone or PC.
3. Paste a link, pick a folder, press Download.
4. Use the file manager to move the file where it belongs.

Direct HTTP and HTTPS links work. Torrents, Mega and links that need a login do not.

## Licence

GPL-3.0. See `LICENSE`.
