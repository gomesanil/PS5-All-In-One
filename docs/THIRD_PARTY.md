# Third-party components

PS5 Download Manager is GPL-3.0-or-later. The parts below come from elsewhere.

## BlueBird (GPL-3.0-or-later)

From BlueBird, the maintainer's sibling project, which took them from OmniPad CE:

- `src/log.c`, `src/log.h`: unchanged but for the kernel log tag.
- `src/util.c`, `src/launcher.c`, `src/ui_text.c`, `src/web.c`, `src/main.c`: adapted (names, paths, texts, routes).
- `tools/embed_web.py`, `tools/check_i18n.py`, `tools/make_icon.py`, `ps5.mk`, `Makefile`: adapted.

## Mozilla root certificates (MPL-2.0)

`certs/mozilla-roots.pem` holds the root certificates Mozilla trusts for websites, as shipped by Ubuntu's `ca-certificates` package (version 20260601~26.04.1, 121 roots). The payload embeds them because the PS5 gives a payload no certificate store of its own. Refresh the file with each release from a current `ca-certificates`:

```bash
cat /usr/share/ca-certificates/mozilla/*.crt > certs/mozilla-roots.pem
```

The certificate data is under the [Mozilla Public License 2.0](https://www.mozilla.org/MPL/2.0/).
