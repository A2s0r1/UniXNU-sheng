// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Qualcomm SM8550 A/B boot-slot switcher for ShengUfs (LUN 0 + LUN 4 GPT + bBootLunEn).
// Pure GPT transform is host-testable when SHENG_SLOT_SWITCH_HOST_TEST is defined.

#ifndef SHENG_SLOT_SWITCH_HOST_TEST
static char gSlotSwitchDiag[192] = "idle";

static void slotDiagSet (const char *step, uint8_t lun, uint32_t a, uint32_t b)
{
  snprintf (gSlotSwitchDiag, sizeof (gSlotSwitchDiag), "%s lun=%u a=0x%x b=0x%x", step, lun, a, b);
  IOLog ("NativeUfs slotSwitch: %s\n", gSlotSwitchDiag);
}

static IOReturn hostWriteGpt4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, uint32_t *scsiOut)
{
  if (!gHost.ready || !src || !blocks || blocks > 4 || (lun != 0 && lun != 4) || lba > 0xffffffffULL) {
    return kIOReturnBadArgument;
  }
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  memcpy (slot.data, src, blocks * 4096U);
  // Use FUA=0 (matching RootCommands.h hostWrite4k) and flush via hostSyncCacheLun afterward.
  uint8_t cdb[10] = { 0x2a, 0x00, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, lun, cdb, 10, 1, blocks * 4096U, 15000000, &scsi);
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  if (scsiOut) *scsiOut = scsi;
  hostSlotGive (slot, pooled);
  return status;
}

static IOReturn hostSyncCacheLun (uint8_t lun)
{
  if (!gHost.ready || (lun != 0 && lun != 4)) return kIOReturnBadArgument;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  uint8_t cdb[10] = { 0x35 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, lun, cdb, 10, 0, 0, 10000000, &scsi);
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  hostSlotGive (slot, pooled);
  return status;
}

// UFS Query Request WRITE ATTRIBUTE (opcode 0x04) for bBootLunEn (idn 0x00).
static IOReturn hostQueryWriteAttr (uint8_t idn, uint32_t value)
{
  if (!gHost.ready) return kIOReturnNotReady;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  if (!hostClearUcd (slot)) { hostSlotGive (slot, pooled); return kIOReturnNotReady; }
  uint8_t *ucd = slot.ucd;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = tag;
  ucd[5] = 0x81;                      // Standard Write Request
  ucd[12] = 0x04;                     // WRITE ATTRIBUTE
  ucd[13] = idn;
  ucd[14] = 0;
  ucd[15] = 0;
  putBe32 (ucd + 20, value);
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (slot, 0, 0, 500000, &ocs);
  if (status == kIOReturnSuccess) status = hostResponseHeader (slot, 0x36, 0, tag);
  if (status == kIOReturnSuccess) {
    const uint8_t *rsp = ucd + kRspOffset;
    if (rsp[12] != 0x04 || rsp[13] != idn || rsp[6] != 0) status = kIOReturnError;
  }
  hostSlotGive (slot, pooled);
  return status;
}
#endif

static void slotPutLe32 (uint8_t *at, uint32_t v)
{
  at[0] = uint8_t (v);
  at[1] = uint8_t (v >> 8);
  at[2] = uint8_t (v >> 16);
  at[3] = uint8_t (v >> 24);
}

static void slotPutLe64 (uint8_t *at, uint64_t v)
{
  slotPutLe32 (at, uint32_t (v));
  slotPutLe32 (at + 4, uint32_t (v >> 32));
}

static size_t slotEntryNameAscii (const uint8_t *entry, char out[37])
{
  size_t len = 0;
  for (; len < 36; ++len) {
    const uint8_t lo = entry[56 + 2 * len], hi = entry[57 + 2 * len];
    if (!lo && !hi) break;
    if (hi || lo < 0x20 || lo > 0x7e) { out[0] = 0; return 0; }
    out[len] = static_cast<char> (lo);
  }
  out[len] = 0;
  return len;
}

static bool slotValidateHeader (const uint8_t *hdr, uint64_t expectedLba, uint32_t *outCount,
                                uint64_t *outEntriesLba, uint32_t *outEntriesCrc, uint64_t *outOtherLba)
{
  if (le32 (hdr) != 0x20494645U || le32 (hdr + 4) != 0x54524150U || le32 (hdr + 84) != 128) return false;
  const uint32_t headerBytes = le32 (hdr + 12);
  if (le32 (hdr + 8) != 0x00010000U || headerBytes < 92 || headerBytes > 4096 || le32 (hdr + 20)) return false;
  if (le64 (hdr + 24) != expectedLba) return false;
  if (rootCrc32 (hdr, headerBytes, true) != le32 (hdr + 16)) return false;
  const uint32_t count = le32 (hdr + 80);
  if (!count || count > 128) return false;
  *outCount = count;
  *outEntriesLba = le64 (hdr + 72);
  *outEntriesCrc = le32 (hdr + 88);
  *outOtherLba = le64 (hdr + 32);
  return true;
}

// Inspect LUN 4 GPT entry array and return active slot: 0=A, 1=B, -1=unknown.
static int slotDetectActiveInEntries (const uint8_t *entries, uint32_t count)
{
  int bootA = -1, bootB = -1;
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t *e = entries + i * 128;
    if (!rootEntryUsed (e)) continue;
    char name[37];
    if (!slotEntryNameAscii (e, name)) continue;
    if (strcmp (name, "boot_a") == 0) bootA = int (i);
    else if (strcmp (name, "boot_b") == 0) bootB = int (i);
  }
  if (bootA < 0 || bootB < 0) return -1;
  const uint64_t attrA = le64 (entries + bootA * 128 + 48);
  const uint64_t attrB = le64 (entries + bootB * 128 + 48);
  const bool activeA = (attrA & (1ULL << 50)) != 0;
  const bool activeB = (attrB & (1ULL << 50)) != 0;
  if (activeA && !activeB) return 0;
  if (activeB && !activeA) return 1;
  return -1;
}

// Transform all *_a / *_b partition pairs in `entries` to make `targetSlot` (0=A, 1=B) active.
// Returns number of swapped pairs (>0 on success), or -1 on error.
static int slotTransformEntries (uint8_t *entries, uint32_t count, int targetSlot)
{
  if (targetSlot != 0 && targetSlot != 1) return -1;
  int pairs = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint8_t *ea = entries + i * 128;
    if (!rootEntryUsed (ea)) continue;
    char nameA[37];
    const size_t lenA = slotEntryNameAscii (ea, nameA);
    if (lenA < 3 || nameA[lenA - 2] != '_' || nameA[lenA - 1] != 'a') continue;
    char wantB[37];
    memcpy (wantB, nameA, lenA + 1);
    wantB[lenA - 1] = 'b';
    uint8_t *eb = nullptr;
    for (uint32_t j = 0; j < count; ++j) {
      uint8_t *cand = entries + j * 128;
      if (!rootEntryUsed (cand)) continue;
      char nameB[37];
      if (slotEntryNameAscii (cand, nameB) == lenA && strcmp (nameB, wantB) == 0) {
        eb = cand;
        break;
      }
    }
    if (!eb) continue;
    // Swap 16-byte Partition Type GUIDs between *_a and *_b.
    uint8_t tmpGuid[16];
    memcpy (tmpGuid, ea, 16);
    memcpy (ea, eb, 16);
    memcpy (eb, tmpGuid, 16);
    uint8_t *target = targetSlot == 0 ? ea : eb;
    uint8_t *other = targetSlot == 0 ? eb : ea;
    uint64_t attrT = le64 (target + 48);
    uint64_t attrO = le64 (other + 48);
    if (strcmp (nameA, "boot_a") == 0) {
      // Target boot_*: priority=3, active=1, tries=7, successful=0, unbootable=0 (byte 54 = 0x3f).
      attrT = (attrT & ~0x00ff000000000000ULL) | 0x003f000000000000ULL;
      // Non-target boot_*: clear active bit (0x04), set priority=2 (0x02), keep remaining flags.
      attrO = (attrO & ~0x0007000000000000ULL) | 0x0002000000000000ULL;
    } else {
      attrT |= (1ULL << 50);
      attrO &= ~(1ULL << 50);
    }
    slotPutLe64 (target + 48, attrT);
    slotPutLe64 (other + 48, attrO);
    ++pairs;
  }
  return pairs;
}

#ifndef SHENG_SLOT_SWITCH_HOST_TEST
static int slotSwitchOneLun (uint8_t lun, int targetSlot, bool dryRun, int *detectedSlotOut)
{
  uint8_t *priHdr = static_cast<uint8_t *> (IOMalloc (4096));
  uint8_t *bakHdr = static_cast<uint8_t *> (IOMalloc (4096));
  uint8_t *entries = static_cast<uint8_t *> (IOMalloc (4 * 4096));
  uint8_t *verifyHdr = static_cast<uint8_t *> (IOMalloc (4096));
  int rc = -1;
  if (!priHdr || !bakHdr || !entries || !verifyHdr) {
    slotDiagSet ("oom", lun, 0, 0);
  } else {
    uint32_t priCount = 0, priEntCrc = 0, bakCount = 0, bakEntCrc = 0, scsi = 0;
    uint64_t priEntLba = 0, bakLba = 0, bakEntLba = 0, bakOtherLba = 0;
    IOReturn st = hostRead4k (lun, 1, 1, priHdr);
    if (st != kIOReturnSuccess) {
      slotDiagSet ("read_pri_hdr", lun, uint32_t (st), 0);
    } else if (!slotValidateHeader (priHdr, 1, &priCount, &priEntLba, &priEntCrc, &bakLba)) {
      slotDiagSet ("val_pri_hdr", lun, le32 (priHdr), le32 (priHdr + 16));
    } else if ((st = hostRead4k (lun, bakLba, 1, bakHdr)) != kIOReturnSuccess) {
      slotDiagSet ("read_bak_hdr", lun, uint32_t (st), uint32_t (bakLba));
    } else if (!slotValidateHeader (bakHdr, bakLba, &bakCount, &bakEntLba, &bakEntCrc, &bakOtherLba) ||
               bakOtherLba != 1 || priCount != bakCount) {
      slotDiagSet ("val_bak_hdr", lun, priCount, bakCount);
    } else {
      const uint32_t blocks = (priCount * 128 + 4095) / 4096;
      if (blocks < 1 || blocks > 4) {
        slotDiagSet ("bad_blocks", lun, blocks, priCount);
      } else if ((st = hostRead4k (lun, priEntLba, blocks, entries)) != kIOReturnSuccess) {
        slotDiagSet ("read_entries", lun, uint32_t (st), blocks);
      } else if (rootCrc32 (entries, priCount * 128) != priEntCrc) {
        slotDiagSet ("entries_crc", lun, rootCrc32 (entries, priCount * 128), priEntCrc);
      } else {
        if (detectedSlotOut) *detectedSlotOut = slotDetectActiveInEntries (entries, priCount);
        if (dryRun) {
          rc = 0;
        } else if (slotTransformEntries (entries, priCount, targetSlot) <= 0) {
          slotDiagSet ("transform", lun, uint32_t (targetSlot), priCount);
        } else {
          const uint32_t newEntCrc = rootCrc32 (entries, priCount * 128);
          const uint32_t priHdrBytes = le32 (priHdr + 12);
          const uint32_t bakHdrBytes = le32 (bakHdr + 12);
          slotPutLe32 (bakHdr + 88, newEntCrc);
          slotPutLe32 (bakHdr + 16, rootCrc32 (bakHdr, bakHdrBytes, true));
          slotPutLe32 (priHdr + 88, newEntCrc);
          slotPutLe32 (priHdr + 16, rootCrc32 (priHdr, priHdrBytes, true));
          // UEFI backup-first write order, then SYNCHRONIZE CACHE(10) + readback check.
          if ((st = hostWriteGpt4k (lun, bakEntLba, blocks, entries, &scsi)) != kIOReturnSuccess) {
            slotDiagSet ("wr_bak_ent", lun, uint32_t (st), scsi);
          } else if ((st = hostWriteGpt4k (lun, bakLba, 1, bakHdr, &scsi)) != kIOReturnSuccess) {
            slotDiagSet ("wr_bak_hdr", lun, uint32_t (st), scsi);
          } else if ((st = hostWriteGpt4k (lun, priEntLba, blocks, entries, &scsi)) != kIOReturnSuccess) {
            slotDiagSet ("wr_pri_ent", lun, uint32_t (st), scsi);
          } else if ((st = hostWriteGpt4k (lun, 1, 1, priHdr, &scsi)) != kIOReturnSuccess) {
            slotDiagSet ("wr_pri_hdr", lun, uint32_t (st), scsi);
          } else if ((st = hostSyncCacheLun (lun)) != kIOReturnSuccess) {
            slotDiagSet ("sync_cache", lun, uint32_t (st), 0);
          } else if ((st = hostRead4k (lun, 1, 1, verifyHdr)) != kIOReturnSuccess || memcmp (verifyHdr, priHdr, 4096) != 0) {
            slotDiagSet ("verify_pri", lun, uint32_t (st), le32 (verifyHdr + 16));
          } else if ((st = hostRead4k (lun, bakLba, 1, verifyHdr)) != kIOReturnSuccess || memcmp (verifyHdr, bakHdr, 4096) != 0) {
            slotDiagSet ("verify_bak", lun, uint32_t (st), le32 (verifyHdr + 16));
          } else {
            rc = 0;
          }
        }
      }
    }
  }
  if (verifyHdr) IOFree (verifyHdr, 4096);
  if (entries) IOFree (entries, 4 * 4096);
  if (bakHdr) IOFree (bakHdr, 4096);
  if (priHdr) IOFree (priHdr, 4096);
  return rc;
}

extern "C" size_t native_ufs_boot_slot_diag (char *buf, size_t cap)
{
  if (!buf || !cap) return 0;
  size_t len = strlen (gSlotSwitchDiag);
  if (len >= cap) len = cap - 1;
  memcpy (buf, gSlotSwitchDiag, len);
  buf[len] = 0;
  return len;
}

extern "C" int native_ufs_boot_slot_control (int set, int value)
{
  if (!gHost.ready) { slotDiagSet ("not_ready", 0, 0, 0); return -1; }
  int current = -1;
  if (slotSwitchOneLun (4, 0, true, &current) != 0 || current < 0) return -1;
  if (!set) return current;
  if (value != 0 && value != 1) return -1;
  if (value == current) { slotDiagSet ("noop", 4, uint32_t (current), uint32_t (value)); return current; }
  // Validate LUN 0 GPT before modifying anything.
  if (slotSwitchOneLun (0, value, true, nullptr) != 0) return -1;
  if (slotSwitchOneLun (0, value, false, nullptr) != 0) return -1;
  if (slotSwitchOneLun (4, value, false, nullptr) != 0) return -1;
  // Update UFS bBootLunEn (0x00): 1 = LUN 1 (xbl_a), 2 = LUN 2 (xbl_b).
  const IOReturn qst = hostQueryWriteAttr (0x00, value == 0 ? 1U : 2U);
  if (qst != kIOReturnSuccess) {
    slotDiagSet ("boot_lun_en", 0, uint32_t (qst), value == 0 ? 1U : 2U);
    return -1;
  }
  slotDiagSet ("ok", 4, uint32_t (current), uint32_t (value));
  return value;
}
#endif
