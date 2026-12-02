#!/usr/bin/env python3
"""Our changes to libarchive's RAR5 reader, applied by tools/get-deps.sh. Running it twice changes nothing."""
from pathlib import Path

F = Path(__file__).resolve().parent.parent / "third_party/libarchive-3.8.11/libarchive/archive_read_support_format_rar5.c"
CHANGES = [
    # Dictionaries above 64 MB were refused; large archives use up to 1 GB
    ("window_size > (64 * 1024 * 1024)", "window_size > (1024 * 1024 * 1024)"),
    # Encrypted data is padded to 16 bytes: what follows the last block is not another block
    ("		rar5->file.bytes_remaining -= rar5->cstate.cur_block_size;\n	} else if(rar5->cstate.switch_multivolume) {",
     "		rar5->file.bytes_remaining -= rar5->cstate.cur_block_size;\n"
     "		if(bf_is_last_block(&rar5->last_block_hdr) && !rar5->main.volume &&\n"
     "		    rar5->file.bytes_remaining > 0 && rar5->file.bytes_remaining < 16) {\n"
     "			if(ARCHIVE_OK != consume(a, rar5->file.bytes_remaining))\n"
     "				return ARCHIVE_FATAL;\n"
     "			rar5->file.bytes_remaining = 0;\n"
     "		}\n"
     "	} else if(rar5->cstate.switch_multivolume) {"),
]
s = F.read_text(encoding="utf-8")
for old, new in CHANGES:
    if new in s:
        continue
    assert s.count(old) == 1, old[:60]
    s = s.replace(old, new)
F.write_text(s, encoding="utf-8", newline="\n")
print("libarchive patched")
