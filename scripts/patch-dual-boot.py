#!/usr/bin/env python3
"""Patch ShengUfs/RootLayout.h and board.toml for unixnu dual-boot builds.

1. ShengUfs/RootLayout.h: prefer GPT partition named "unixnu" on LUN 0 and fall
   back to "userdata" if no "unixnu" partition exists (preserves single-boot
   compatibility and host test fixtures).
2. board.toml: override macOS 27.3 runtime data_gib to match the dual-boot
   unixnu partition size (leaving ~20 GiB for root image + 1 GiB log reserve).
"""
import argparse
import re
import shutil
from pathlib import Path


OLD_ROOT_SEARCH = '''  static const char wanted[] = "userdata";
  bool found = false;
  for (uint32_t index = 0; index < count; index++) {
    const uint8_t *entry = gScratch + index * 128;
    if (!rootEntryUsed (entry)) continue;
    uint64_t entryFirst = le64 (entry + 32), entryLast = le64 (entry + 40);
    if (entryFirst < first || entryLast < entryFirst || entryLast > last) {
      *why = "GPT partition bounds";
      return false;
    }
    for (uint32_t prior = 0; prior < index; ++prior) {
      const uint8_t *other = gScratch + prior * 128;
      if (rootEntryUsed (other) && entryFirst <= le64 (other + 40) && le64 (other + 32) <= entryLast) {
        *why = "GPT partition overlap";
        return false;
      }
    }
    bool match = true;
    for (unsigned c = 0; c < sizeof (wanted); c++) {
      if (entry[56 + 2 * c] != static_cast<uint8_t> (wanted[c]) || entry[57 + 2 * c] != 0) {
        match = false;
        break;
      }
    }
    if (match) {
      if (found) {
        *why = "duplicate userdata partition";
        return false;
      }
      layout->userdataFirst = le64 (entry + 32);
      layout->userdataLast = le64 (entry + 40);
      found = true;
    }
  }'''

NEW_ROOT_SEARCH = '''  static const char wantedPrimary[] = "unixnu";
  static const char wantedFallback[] = "userdata";
  bool foundPrimary = false, foundFallback = false;
  uint64_t fallbackFirst = 0, fallbackLast = 0;
  for (uint32_t index = 0; index < count; index++) {
    const uint8_t *entry = gScratch + index * 128;
    if (!rootEntryUsed (entry)) continue;
    uint64_t entryFirst = le64 (entry + 32), entryLast = le64 (entry + 40);
    if (entryFirst < first || entryLast < entryFirst || entryLast > last) {
      *why = "GPT partition bounds";
      return false;
    }
    for (uint32_t prior = 0; prior < index; ++prior) {
      const uint8_t *other = gScratch + prior * 128;
      if (rootEntryUsed (other) && entryFirst <= le64 (other + 40) && le64 (other + 32) <= entryLast) {
        *why = "GPT partition overlap";
        return false;
      }
    }
    bool matchPrimary = true;
    for (unsigned c = 0; c < sizeof (wantedPrimary); c++) {
      if (entry[56 + 2 * c] != static_cast<uint8_t> (wantedPrimary[c]) || entry[57 + 2 * c] != 0) {
        matchPrimary = false;
        break;
      }
    }
    if (matchPrimary) {
      if (foundPrimary) {
        *why = "duplicate unixnu partition";
        return false;
      }
      layout->userdataFirst = le64 (entry + 32);
      layout->userdataLast = le64 (entry + 40);
      foundPrimary = true;
    }
    bool matchFallback = true;
    for (unsigned c = 0; c < sizeof (wantedFallback); c++) {
      if (entry[56 + 2 * c] != static_cast<uint8_t> (wantedFallback[c]) || entry[57 + 2 * c] != 0) {
        matchFallback = false;
        break;
      }
    }
    if (matchFallback) {
      if (foundFallback) {
        *why = "duplicate userdata partition";
        return false;
      }
      fallbackFirst = le64 (entry + 32);
      fallbackLast = le64 (entry + 40);
      foundFallback = true;
    }
  }
  if (!foundPrimary && foundFallback) {
    layout->userdataFirst = fallbackFirst;
    layout->userdataLast = fallbackLast;
    foundPrimary = true;
  }
  const bool found = foundPrimary;'''


def patch_root_layout(path: Path) -> None:
    text = path.read_text()
    if 'wantedPrimary[] = "unixnu"' in text:
        print(f"{path}: already patched for unixnu dual-boot")
        return
    if OLD_ROOT_SEARCH not in text:
        raise SystemExit(f"error: expected userdata search block not found in {path}")
    updated = text.replace(OLD_ROOT_SEARCH, NEW_ROOT_SEARCH, 1)
    path.write_text(updated)
    print(f"{path}: patched to prefer 'unixnu' partition with 'userdata' fallback")


def patch_board_toml(path: Path, data_gib: int) -> None:
    text = path.read_text()
    section_marker = '["os_overrides"."macos-27.3-26C5035r"."payload"."runtime"]'
    idx = text.find(section_marker)
    if idx == -1:
        raise SystemExit(f"error: {section_marker} not found in {path}")
    head = text[:idx]
    tail = text[idx:]
    next_sec = tail.find("\n[", len(section_marker))
    section = tail if next_sec == -1 else tail[:next_sec]
    rest = "" if next_sec == -1 else tail[next_sec:]
    new_section, count = re.subn(
        r'^("data_gib"\s*=\s*)\d+\s*$',
        rf"\g<1>{data_gib}",
        section,
        count=1,
        flags=re.MULTILINE,
    )
    if count != 1:
        raise SystemExit(f"error: failed to update macOS data_gib in {path} (matches={count})")
    updated = head + new_section + rest
    # Temporary workaround for UniXNU-sheng#282: aks-keybag=1 breaks Privacy & Security admin auth
    # for ShadowHash users ("ACM data was provided, only a SEP credential can be used").
    if '"aks-keybag=1", ' in updated:
        updated = updated.replace('"aks-keybag=1", ', '', 1)
        print(f"{path}: temporarily stripped aks-keybag=1 (UniXNU-sheng#282)")
    path.write_text(updated)
    print(f"{path}: set macOS 27.3 data_gib = {data_gib}")


def patch_slot_switch(ufs_dir: Path, header_src: Path) -> None:
    dst = ufs_dir / "SlotSwitch.h"
    shutil.copyfile(header_src, dst)
    native_ufs = ufs_dir / "NativeUfs.cpp"
    text = native_ufs.read_text()
    if '#include "SlotSwitch.h"' in text:
        print(f"{native_ufs}: already includes SlotSwitch.h")
        return
    marker = 'extern "C" int native_ufs_part_find ('
    if marker not in text:
        raise SystemExit(f"error: marker not found in {native_ufs}")
    native_ufs.write_text(text.replace(marker, '#include "SlotSwitch.h"\n\n' + marker, 1))
    print(f"{native_ufs}: wired SlotSwitch.h (native_ufs_boot_slot_control)")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root-layout", type=Path, required=True, help="Path to ShengUfs/RootLayout.h")
    parser.add_argument("--board-toml", type=Path, required=True, help="Path to board.toml")
    parser.add_argument("--data-gib", type=int, required=True, help="macOS persistent Data store size in GiB")
    args = parser.parse_args()
    if not (16 <= args.data_gib <= 900):
        raise SystemExit(f"error: data_gib out of range (16..900): {args.data_gib}")
    patch_root_layout(args.root_layout)
    patch_board_toml(args.board_toml, args.data_gib)
    slot_header = Path(__file__).resolve().parent / "sheng-slot-switch.h"
    if slot_header.is_file():
        patch_slot_switch(args.root_layout.parent, slot_header)


if __name__ == "__main__":
    main()
