# PS5 Download Manager

A payload for jailbroken PS5 consoles. Paste a link on a web page served by the console, and the PS5 downloads the file straight to the folder you choose, using several connections at once to go faster. It extracts archives on the console too, and a small file manager on the same page moves, copies, renames and deletes files.

Download: [latest release](https://github.com/jpemendonca/PS5-Download-Manager/releases/latest). Tutorial em português: [imagem passo a passo](docs/images/tutorial-pt.png).

## How to use it

1. Send `PS5-Download-Manager.elf` to the PS5 with your payload loader and start it. A notification shows the address of the page.
2. Open the page from the tile in the Media tab, or go to `http://<PS5_IP>:8130` on a phone or PC on the same network. The page on the PS5 shows a QR code that opens it on your phone, where pasting a link is easier. Both screens show the progress.
3. Paste one or more links, pick a folder, press Download.
4. In the Files tab, or in the download history, extract the file if it is an archive, and move it where it belongs.

![Step by step](docs/images/tutorial-en.png)

## What it does

Downloads:

- Up to 64 connections per file, 32 by default. If the server takes fewer, the download goes on with the ones it accepts.
- Pause, resume (also after a restart of the payload), retry, and a new link for a download whose link expired. Cancelling deletes what was downloaded.
- Several links at once, one per line.
- Saves to the console or straight to an external drive, with favourite folders and a speed limit.
- A history of finished and cancelled downloads, where each file can be extracted, moved or deleted.
- Asks the console to stay awake while it works.

Archives:

- Extracts zip, rar, 7z, tar, tar.gz and tar.xz on the console, also with a password or split in parts.
- Extracts into a new subfolder or straight into the folder you pick. It checks first that everything fits and never replaces a file.
- Solid archives in the old RAR4 format are not supported.

Files:

- Browse, create folders, rename, copy, move and delete on `/data`, USB drives (`/mnt/usb0` to `/mnt/usb7`), `/mnt/ext0` and `/mnt/ext1`.
- Deleting always asks first. The PS5 has no recycle bin.

The page is in English and Portuguese.

## Which links work

- Direct HTTP and HTTPS links to a file. On file hosts with a captcha, solve it on your phone or PC, then paste the direct link.
- Page links of Pixeldrain, MediaFire, Google Drive, Dropbox and GitHub.
- Sites that ask for a login: paste a "Copy as cURL" command, or fill in a cookie and other headers.

A link that opens any other page is refused with a message saying what to do. Torrents and Mega do not work.

## Good to know

- **HTTPS certificates are not checked.** The PS5 gives a payload no certificate store. Downloads over HTTPS are encrypted, but the payload cannot tell whether the server is the real one.
- **Anyone on your network can open the page.** It has no password. Use it on a network you trust.
- The log is in the Log tab, and on the console at `/data/ps5dm/ps5dm.txt`. Send it along when you report a problem. It holds the hosts and paths of your links, without their query strings.

## Building

Get the extraction libraries once with `bash tools/get-deps.sh`. Then, in WSL or Linux, with the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) in `/opt/ps5-payload-sdk`:

```bash
make test
```

```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk && make
```

To work on the page without a PS5, run the mock server and open `http://127.0.0.1:8130`. Its API is fake: downloads move by themselves and the files live in memory.

```bash
python tools/mock_server.py
```

## Licence

GPL-3.0. See `LICENSE`. Third-party parts are listed in `docs/THIRD_PARTY.md`.
