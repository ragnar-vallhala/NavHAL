/*
 * Copyright (C) 2025 NAVRobotec Pvt Ltd
 * Author: Ragnar Vallhala
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * @file flash.c
 * @brief Standardized HAL Flash key/value storage driver for STM32F4.
 *
 * @details
 * Implements the standardized `hal_flash_*` API declared in
 * `port/cortex-m4/navhal_port_flash.h`: a simple key/value store backed by the on-chip
 * Flash, with compaction between a primary and secondary sector.
 */

#include "common/hal_cache.h"
#include "common/hal_watchdog.h"
#include "internal/hal_flash_ops.h"
#include "navhal_port_flash.h"
#include "common/hal_types.h"
#include "family/flash_reg.h"
#include "utils/util.h"
#include <stddef.h>
#include <stdint.h>

/* Data synchronization barrier — flush the Cortex-M7 write buffer so a flash
 * store reaches the controller before BSY is polled. Portable to the host
 * driver test build (where there is no flash controller to order against). */
#if defined(__arm__) || defined(__thumb__)
#define NAVHAL_FLASH_DSB() __asm volatile("dsb 0xF" ::: "memory")
#else
#define NAVHAL_FLASH_DSB() __atomic_signal_fence(__ATOMIC_SEQ_CST)
#endif

/* ---- Internal low-level flash primitives -------------------------------- */

/* Sized for the fastest core: one pass of the loop below is a few cycles, and a
 * 256 KiB sector on the F7 (216 MHz) takes up to ~2.6 s to erase, which is more
 * than 40 M passes -- the first budget here gave up in the middle of an erase, the
 * controller was then locked and written to while still busy, and the sector was
 * left half-erased. 400 M is ~10 s at 216 MHz, still a backstop.
 *
 * A backstop, not a timeout: the point is that a flash controller which never
 * clears BSY cannot hang the caller forever. A 128 KiB sector erase can approach
 * 2 s on this part, so the cap is deliberately far beyond any real operation --
 * tripping it means the peripheral is wedged, which is a different failure from
 * "this erase is slow".
 *
 * The watchdog kick is the part that matters in a bootloader. The IWDG keeps
 * running across a system reset and is cleared only by a power-on reset, so a
 * loader inherits whatever timeout the application set -- possibly 100 ms --
 * while the erase it is about to do takes twenty times that. Without a kick in
 * here, every update on a watchdog-enabled board resets mid-erase and comes back
 * to a half-erased partition.
 *
 * The status is ignored on purpose: a kick that reports NOT_INITIALIZED means
 * this build has no watchdog running to feed, which is not this function's
 * problem. See hal_flash_raw_program for the case the driver cannot see.
 */
#define FLASH_BSY_SPINS 400000000UL

/* Set when the controller did not finish (the wait timed out). The primitives
 * then stop without touching FLASH_CR -- writing it while BSY is set is ignored
 * at best -- and the public operations report it instead of carrying on. */
static hal_status_t s_flash_fault = HAL_OK;

static hal_status_t _flash_fault_take_(void) {
  hal_status_t f = s_flash_fault;
  s_flash_fault = HAL_OK;
  return f;
}

static hal_status_t _flash_wait_(void) {
  uint32_t spins = FLASH_BSY_SPINS;
  while (FLASH_SR & FLASH_SR_BSY) {
    if (--spins == 0u)
      return HAL_ERR_TIMEOUT;
#if NAVHAL_CONFIG_DRV_WATCHDOG
    if ((spins & 0xFFFFu) == 0u)
      (void)hal_watchdog_kick();
#endif
  }
  return HAL_OK;
}

static void _flash_unlock_(void) {
  if (FLASH_CR & FLASH_CR_LOCK) {
    FLASH_KEYR = FLASH_KEY1;
    FLASH_KEYR = FLASH_KEY2;
  }
}

static void _flash_lock_(void) { FLASH_CR |= FLASH_CR_LOCK; }

/* Flush the flash accelerator after an erase.
 *
 * RM0368 3.5.1 (F4): the data cache can still hold lines from a sector that has
 * just been erased, so a read of that sector returns what was there before -- the
 * erase succeeded in flash and the reader cannot see it. A sector that held code
 * leaves the instruction cache equally stale, so both are reset. A reset is only
 * permitted while the cache is disabled, which is why this is four writes.
 *
 * The F7 exposes one ART accelerator rather than two caches (RM0410 3.4.1), so
 * there is one enable and one reset bit to work with. Note that the Cortex-M7's
 * own L1 data cache sits above this and is not what these bits touch: on that
 * part a read-after-erase also wants the cache driver, which is why the test
 * that found this is F4-only for now.
 *
 * Prefetch and the wait states are left alone: clock.c owns them, and clearing
 * the latency here would be a far worse bug than the one this fixes.
 *
 * Found by a test that erased a sector and read it back: it saw the pattern it
 * had programmed a step earlier, with the erase reporting success.
 */
static void _flash_cache_flush_(void) {
#if defined(FLASH_ACR_DCEN)
  const uint32_t enables = FLASH_ACR_ICEN | FLASH_ACR_DCEN;
  const uint32_t resets = FLASH_ACR_ICRST | FLASH_ACR_DCRST;
#else
  const uint32_t enables = FLASH_ACR_ARTEN;
  const uint32_t resets = FLASH_ACR_ARTRST;
#endif
  uint32_t keep = FLASH_ACR & ~(enables | resets);
  uint32_t on = FLASH_ACR & enables;

  FLASH_ACR = keep;           /* off: a reset is only valid while disabled */
  FLASH_ACR = keep | resets;  /* reset */
  FLASH_ACR = keep;           /* release */
  FLASH_ACR = keep | on;      /* back on, but only what was on before */
}

/* The Cortex-M7's own L1 data cache sits above the flash accelerator and is not
 * touched by the ART reset above: a line read before a program or an erase keeps
 * answering with what the flash held then. The store reads back what it has just
 * written (the record it is about to validate, the chain it extends, a sector it
 * has just erased), so each program and erase drops the lines it changed. Flash
 * is never written through the cache, so a line is never dirty and dropping it
 * loses nothing. Compiled out where there is no cache driver. */
#if NAVHAL_CONFIG_DRV_CACHE
static void _flash_dcache_sync_(uint32_t addr, uint32_t len) {
  if (!hal_dcache_is_enabled())
    return;
  uint32_t a = addr & ~31u;
  uint32_t e = (addr + len + 31u) & ~31u;
  (void)hal_dcache_invalidate((void *)(uintptr_t)a, e - a);
}
#else
#define _flash_dcache_sync_(addr, len) ((void)0)
#endif

#ifdef NAVHAL_HOST_FLASH_SIM
/* The host power-fail test replaces the two primitives that change flash, so it
 * can stop the "power" at any program or erase and look at what is left. */
extern void navhal_sim_flash_erase_sector(uint8_t sector);
extern void navhal_sim_flash_program_half(uint32_t addr, uint16_t data);
static void _flash_erase_sector_(uint8_t sector) {
  navhal_sim_flash_erase_sector(sector);
}
#else
static void _flash_erase_sector_(uint8_t sector) {
  _flash_unlock_();
  if (_flash_wait_() != HAL_OK) {
    s_flash_fault = HAL_ERR_TIMEOUT; /* busy before we began: leave CR alone */
    return;
  }
  FLASH_CR &= ~FLASH_CR_SNB_Msk;
  FLASH_CR |= FLASH_CR_SER | ((sector & 0xF) << FLASH_CR_SNB_Pos);
  FLASH_CR |= FLASH_CR_STRT;
  if (_flash_wait_() != HAL_OK) {
    s_flash_fault = HAL_ERR_TIMEOUT; /* still erasing: no CR write, no lock */
    return;
  }
  FLASH_CR &= ~FLASH_CR_SER;
  _flash_lock_();
  _flash_cache_flush_();
  if (sector == (uint8_t)PRIMARY_FLASH_SECTOR)
    _flash_dcache_sync_((uint32_t)FLASH_PRIMARY_STORAGE_START,
                        (uint32_t)(FLASH_PRIMARY_STORAGE_END -
                                   FLASH_PRIMARY_STORAGE_START));
  else if (sector == (uint8_t)SECONDARY_FLASH_SECTOR)
    _flash_dcache_sync_((uint32_t)FLASH_SECONDARY_STORAGE_START,
                        (uint32_t)(FLASH_SECONDARY_STORAGE_END -
                                   FLASH_SECONDARY_STORAGE_START));
}
#endif

static NAVHAL_UNUSED void _flash_program_word_(uint32_t addr, uint32_t data) {
  _flash_unlock_();
  (void)_flash_wait_();
  FLASH_CR &= ~FLASH_CR_PSIZE_Msk;
  FLASH_CR |= (0x2U << FLASH_CR_PSIZE_Pos); // x32 programming
  FLASH_CR |= FLASH_CR_PG;

  *(volatile uint32_t *)addr = data;
  /* The store to flash (Normal memory) can sit in the Cortex-M7 write buffer;
   * without a barrier, _flash_wait_ reads BSY before the program has started,
   * returns immediately, and PG is cleared before the write commits — the
   * write is silently lost. A DSB forces the store to reach the flash
   * controller first. Harmless on Cortex-M4. */
  NAVHAL_FLASH_DSB();

  (void)_flash_wait_();
  FLASH_CR &= ~FLASH_CR_PG;
  _flash_lock_();
}

#ifdef NAVHAL_HOST_FLASH_SIM
static void _flash_program_half_word_(uint32_t addr, uint16_t data) {
  navhal_sim_flash_program_half(addr, data);
}
#else
static void _flash_program_half_word_(uint32_t addr, uint16_t data) {
  _flash_unlock_();
  if (_flash_wait_() != HAL_OK) {
    s_flash_fault = HAL_ERR_TIMEOUT;
    return;
  }
  FLASH_CR &= ~FLASH_CR_PSIZE_Msk;
  FLASH_CR |= (0x1U << FLASH_CR_PSIZE_Pos); // x16 programming
  FLASH_CR |= FLASH_CR_PG;

  *(volatile uint16_t *)addr = data;
  /* Flush the Cortex-M7 write buffer before polling BSY (see the word-program
   * variant above for why this is required). Harmless on Cortex-M4. */
  NAVHAL_FLASH_DSB();

  if (_flash_wait_() != HAL_OK) {
    s_flash_fault = HAL_ERR_TIMEOUT;
    return;
  }
  FLASH_CR &= ~FLASH_CR_PG;
  _flash_lock_();
  _flash_dcache_sync_(addr, 2u);
}
#endif

static NAVHAL_UNUSED uint32_t _flash_read_word_(uint32_t addr) {
  return *(volatile uint32_t *)addr;
}

static uint16_t _flash_read_half_word_(uint32_t addr) {
  return *(volatile uint16_t *)addr;
}

static uint8_t _flash_calculate_crc_(const uint8_t *value, uint8_t size) {
  if (size == 0)
    return 0;
  uint8_t crc = value[0];
  for (int i = 1; i < size; i++) {
    crc ^= value[i];
  }
  return crc;
}

/* ---- Internal record / storage helpers ---------------------------------- */

static hal_status_t _flash_write_data_(uint32_t addr, const uint8_t *data,
                                       uint8_t size) {
  if (size == 0)
    return HAL_ERR_IO;

  /* 16 bits: a 255-byte value pads to 256, which wrapped to 0 in a uint8_t and
   * wrote nothing at all. */
  uint16_t padded_size = (size % 2 == 0) ? size : (uint16_t)(size + 1u);
  uint16_t half_word = 0;

  for (uint16_t i = 0; i < padded_size; i += 2) {
    if (i + 1 < size) {
      // Normal case: 2 valid bytes
      half_word = (data[i + 1] << 8) | data[i];
    } else {
      // Last odd byte — pad with 0xFF (or 0x00 if you prefer)
      half_word = (0xFF << 8) | data[i];
    }
    _flash_program_half_word_(addr, half_word);
    addr += 2;
  }

  return HAL_OK;
}

static NAVHAL_UNUSED hal_status_t _flash_read_data_(uint32_t addr,
                                                    uint8_t *data,
                                                    uint8_t size) {
  if (size == 0)
    return HAL_ERR;

  uint8_t padded_size = (size % 2 == 0) ? size : size + 1;
  uint16_t half_word = 0;
  for (uint8_t i = 0; i < padded_size; i += 2) {
    half_word = _flash_read_half_word_(addr);
    if (i + 1 < size) {
      // Normal case: 2 valid bytes
      data[i] = half_word & (0xFF);
      data[i + 1] = (half_word >> 8) & (0xFF);
    } else {
      data[i] = half_word & (0xFF);
    }

    addr += 2;
  }
  return HAL_OK;
}

/* ---- Records, and what a power cut can leave behind ---------------------
 *
 * The on-flash format is unchanged: a 6-byte header (magic, key, size, status,
 * reserved, crc) and the value, padded to an even length. What changed is the
 * ORDER things are written in, so that a power cut at any program or erase leaves
 * either the old state or the new one and never a mixture:
 *
 *  - A record is written in the dark: crc, size with status "empty", the value,
 *    the magic and key, and only then is the status programmed to VALID. That last
 *    step is the commit: it clears seven bits of one byte, and a half-programmed
 *    byte is never exactly 0x01, so a record is valid completely or not at all.
 *  - The record a save replaces is deleted AFTER the new one is valid, so there is
 *    always one valid copy. If the cut falls between the two there are briefly two
 *    valid records of the key, and a lookup takes the LAST.
 *  - Compaction copies the live records to the other sector, seals the copy with a
 *    marker that carries its length and a checksum, and only then erases the
 *    original. A copy without a valid marker is thrown away; a copy with one is
 *    trusted and finished. _flash_recover_ does that at the start of every
 *    operation, so no boot-time hook is needed.
 */

#define FLASH_COMMIT_MAGIC 0xC5u
#define FLASH_COMMIT_SIG 0xA7u
#define FLASH_HDR ((uint32_t)sizeof(hal_flash_record_t))

#define KV_P_START ((uint32_t)FLASH_PRIMARY_STORAGE_START)
#define KV_P_END ((uint32_t)FLASH_PRIMARY_STORAGE_END)
#define KV_S_START ((uint32_t)FLASH_SECONDARY_STORAGE_START)
#define KV_S_END ((uint32_t)FLASH_SECONDARY_STORAGE_END)

static const hal_flash_record_t *_rec_at_(uint32_t addr) {
  return (const hal_flash_record_t *)(uintptr_t)addr;
}

/* Header plus value padded to a half-word: where the next record starts. */
static uint32_t _rec_span_(const hal_flash_record_t *r) {
  return FLASH_HDR + (((uint32_t)r->size + 1u) & ~1u);
}

/* The address just past the last well-formed record. Stops at a header without
 * the magic (blank or torn) and at one whose size would run off the sector. */
static uint32_t _chain_end_(uint32_t start, uint32_t end) {
  uint32_t p = start;
  while (p + FLASH_HDR <= end) {
    const hal_flash_record_t *r = _rec_at_(p);
    if (r->magic != FLASH_MAGIC_NUMBER)
      break;
    uint32_t span = _rec_span_(r);
    if (p + span > end)
      break;
    p += span;
  }
  return p;
}

static bool _blank_(uint32_t addr, uint32_t n) {
  for (uint32_t i = 0; i < n; i++)
    if (*(const volatile uint8_t *)(uintptr_t)(addr + i) != 0xFFu)
      return false;
  return true;
}

/* Where the next record goes, or 0 when the sector is full or has something
 * torn at its end -- which is the same answer, because compaction clears both. */
static uint32_t _flash_find_next_free(void) {
  uint32_t p = _chain_end_(KV_P_START, KV_P_END);
  if (p + FLASH_HDR > KV_P_END || !_blank_(p, FLASH_HDR))
    return 0u;
  return p;
}

/* The last valid record of a key: the newest, if a cut left two. */
static const hal_flash_record_t *_flash_find_last_valid_(uint8_t key) {
  const hal_flash_record_t *found = NULL;
  uint32_t end = _chain_end_(KV_P_START, KV_P_END);
  for (uint32_t p = KV_P_START; p < end; p += _rec_span_(_rec_at_(p))) {
    const hal_flash_record_t *r = _rec_at_(p);
    if (r->key == key && r->status == FLASH_VALID)
      found = r;
  }
  return found;
}

static void _flash_program_status_(const hal_flash_record_t *r, uint8_t status) {
  /* size and status share a half-word; the size is rewritten unchanged. */
  _flash_program_half_word_((uint32_t)(uintptr_t)r + 2u,
                            (uint16_t)(r->size | ((uint16_t)status << 8)));
}

/* Delete every valid record of a key except `keep` (NULL keeps none). */
static uint32_t _flash_delete_valid_(uint8_t key, const hal_flash_record_t *keep) {
  uint32_t n = 0;
  uint32_t end = _chain_end_(KV_P_START, KV_P_END);
  for (uint32_t p = KV_P_START; p < end; p += _rec_span_(_rec_at_(p))) {
    const hal_flash_record_t *r = _rec_at_(p);
    if (r != keep && r->key == key && r->status == FLASH_VALID) {
      _flash_program_status_(r, FLASH_DELETED);
      n++;
    }
  }
  return n;
}

static void _flash_copy_(uint32_t dst, uint32_t src, uint32_t n) {
  for (uint32_t i = 0; i < n; i += 2u)
    _flash_program_half_word_(dst + i, _flash_read_half_word_(src + i));
}

static uint16_t _flash_fletcher16_(uint32_t addr, uint32_t len) {
  uint32_t a = 0, b = 0;
  for (uint32_t i = 0; i < len; i++) {
    a = (a + *(const volatile uint8_t *)(uintptr_t)(addr + i)) % 255u;
    b = (b + a) % 255u;
  }
  return (uint16_t)((b << 8) | a);
}

/* Erase a KV sector and look: an erase that did not take (a controller that
 * timed out, a write-protected sector) must be an error, not a copy onto
 * un-erased flash. */
static bool _flash_erase_checked_(uint8_t sector) {
  _flash_erase_sector_(sector);
  if (_flash_fault_take_() != HAL_OK)
    return false;
  if (sector == (uint8_t)PRIMARY_FLASH_SECTOR)
    return _blank_(KV_P_START, KV_P_END - KV_P_START);
  return _blank_(KV_S_START, KV_S_END - KV_S_START);
}

/* The sealed length of the copy in the secondary sector, or -1 if it has no
 * valid marker (never written, torn, or the sector was being erased). */
static int32_t _flash_sealed_len_(void) {
  uint32_t m = _chain_end_(KV_S_START, KV_S_END);
  if (m + FLASH_HDR > KV_S_END)
    return -1;
  const volatile uint8_t *b = (const volatile uint8_t *)(uintptr_t)m;
  if (b[0] != FLASH_COMMIT_MAGIC || b[1] != FLASH_COMMIT_SIG)
    return -1;
  /* Half-words: the copy can exceed 64 KiB (up to 255 keys of 255 bytes), and a
   * sector can be 256 KiB, so a 16-bit byte count would truncate. */
  uint32_t len = ((uint32_t)b[2] | ((uint32_t)b[3] << 8)) << 1;
  uint16_t sum = (uint16_t)((uint32_t)b[4] | ((uint32_t)b[5] << 8));
  if (len != m - KV_S_START || _flash_fletcher16_(KV_S_START, len) != sum)
    return -1;
  return (int32_t)len;
}

/* The second half of compaction, from a sealed copy: erase the original, copy
 * back, erase the copy. Safe to run again from the top at any point, because the
 * copy is untouched until the very last step. */
static void _flash_finish_compaction_(uint32_t len) {
  /* If the primary did not erase, stop with the sealed copy intact: copying onto
   * un-erased flash would corrupt it, and erasing the copy would lose the data.
   * The next operation tries again from here. */
  if (!_flash_erase_checked_(PRIMARY_FLASH_SECTOR))
    return;
  _flash_copy_(KV_P_START, KV_S_START, len);
  if (_flash_fault_take_() != HAL_OK)
    return; /* the copy back did not all land: keep the sealed copy */
  _flash_erase_sector_(SECONDARY_FLASH_SECTOR);
}

/* Called first by every operation. A secondary sector that is not blank is a
 * compaction a power cut interrupted: finish it if it was sealed, otherwise it
 * was only a draft and the primary is still whole, so drop it. */
static void _flash_recover_(void) {
  if (_blank_(KV_S_START, FLASH_HDR))
    return;
  int32_t len = _flash_sealed_len_();
  if (len >= 0)
    _flash_finish_compaction_((uint32_t)len);
  else
    _flash_erase_sector_(SECONDARY_FLASH_SECTOR);
}

static hal_status_t _flash_compact_storage_(void) {
  /* Start from a sector known to be blank: the last erase may have been cut. */
  if (!_flash_erase_checked_(SECONDARY_FLASH_SECTOR))
    return HAL_ERR_IO;
  uint32_t dst = KV_S_START;
  uint32_t end = _chain_end_(KV_P_START, KV_P_END);
  for (uint32_t p = KV_P_START; p < end; p += _rec_span_(_rec_at_(p))) {
    const hal_flash_record_t *r = _rec_at_(p);
    if (r->status != FLASH_VALID || _flash_find_last_valid_(r->key) != r)
      continue; /* deleted, pending, torn, or superseded */
    uint32_t span = _rec_span_(r);
    if (dst + span + FLASH_HDR > KV_S_END) { /* the marker needs room too */
      _flash_erase_sector_(SECONDARY_FLASH_SECTOR);
      return HAL_ERR_NO_MEM;
    }
    _flash_copy_(dst, p, span);
    dst += span;
  }
  if (dst + FLASH_HDR > KV_S_END) {
    _flash_erase_sector_(SECONDARY_FLASH_SECTOR);
    return HAL_ERR_NO_MEM;
  }
  if (_flash_fault_take_() != HAL_OK)
    return HAL_ERR_TIMEOUT; /* a draft the next call will drop */
  uint32_t len = dst - KV_S_START;
  /* Seal: length and checksum first, the magic half-word last. */
  _flash_program_half_word_(dst + 2u, (uint16_t)(len >> 1));
  _flash_program_half_word_(dst + 4u, _flash_fletcher16_(KV_S_START, len));
  _flash_program_half_word_(dst, (uint16_t)(FLASH_COMMIT_MAGIC |
                                            ((uint16_t)FLASH_COMMIT_SIG << 8)));
  if (_flash_fault_take_() != HAL_OK)
    return HAL_ERR_TIMEOUT; /* an unsealed draft: the primary is still whole */
  _flash_finish_compaction_(len);
  return _flash_fault_take_();
}

/* ---- Public API --------------------------------------------------------- */

static hal_status_t stm32_flash_save(uint8_t key, const uint8_t *value,
                                     uint8_t size) {
  /* value non-NULL and size != 0: validated by the public layer. */
  (void)_flash_fault_take_();
  _flash_recover_();
  if (_flash_fault_take_() != HAL_OK)
    return HAL_ERR_TIMEOUT;
  uint32_t span = FLASH_HDR + (((uint32_t)size + 1u) & ~1u);
  uint32_t p = _flash_find_next_free();
  if (p == 0u || p + span > KV_P_END) {
    hal_status_t status = _flash_compact_storage_();
    if (status != HAL_OK)
      return status;
    p = _flash_find_next_free();
    if (p == 0u || p + span > KV_P_END)
      return HAL_ERR_IO;
  }

  /* In the dark first (see the block comment above), commit last. */
  uint16_t crc = _flash_calculate_crc_(value, size);
  _flash_program_half_word_(p + 4u, (uint16_t)(0xFFu | ((uint16_t)crc << 8)));
  _flash_program_half_word_(p + 2u,
                            (uint16_t)(size | ((uint16_t)FLASH_EMPTY << 8)));
  hal_status_t status = _flash_write_data_(p + FLASH_HDR, value, size);
  if (status != HAL_OK)
    return status;
  if (_flash_fault_take_() != HAL_OK)
    return HAL_ERR_TIMEOUT; /* never commit a record whose body did not land */
  _flash_program_half_word_(
      p, (uint16_t)(FLASH_MAGIC_NUMBER | ((uint16_t)key << 8)));
  const hal_flash_record_t *rec = _rec_at_(p);
  _flash_program_status_(rec, FLASH_VALID);

  /* Only now does the old value go. A cut before this line leaves two valid
   * records of the key and a lookup takes the later one. */
  (void)_flash_delete_valid_(key, rec);
  return _flash_fault_take_();
}

static hal_status_t stm32_flash_read(uint8_t key, uint8_t *value,
                                     uint8_t *size) {
  /* value and size non-NULL: validated by the public layer. The not-found path
   * below stores *size = 0 unguarded, which faults on Cortex-M7 if that ever
   * stops holding.
   *
   * The contract callers can rely on: HAL_ERR with *size == 0 means the key is
   * absent; HAL_ERR with *size > 0 means a record was found and its CRC failed. */
  _flash_recover_();
  const hal_flash_record_t *last_rec = _flash_find_last_valid_(key);
  if (last_rec == NULL) {
    *size = 0;
    return HAL_ERR;
  }
  const uint8_t *src = ((const uint8_t *)last_rec) + sizeof(hal_flash_record_t);
  *size = last_rec->size;
  hal_memcpy(value, src, *size);
  if (last_rec->crc != _flash_calculate_crc_(value, *size))
    return HAL_ERR;
  return HAL_OK;
}

static hal_status_t stm32_flash_delete(uint8_t key) {
  _flash_recover_();
  /* Every valid record of the key, so a stale one a cut left behind cannot
   * resurface once the newest is gone. */
  return _flash_delete_valid_(key, NULL) == 0u ? HAL_ERR : HAL_OK;
}

static hal_status_t stm32_flash_erase(void) {
  (void)_flash_fault_take_();
  /* The copy first: a copy that survives while the primary is erased would be
   * "recovered" back over what the caller asked to erase. */
  _flash_erase_sector_(SECONDARY_FLASH_SECTOR);
  _flash_erase_sector_(PRIMARY_FLASH_SECTOR);
  return _flash_fault_take_();
}

static bool stm32_flash_needs_compaction(void) {
  return _flash_find_next_free() == 0u;
}

/* ---- Raw partition access, for a loader writing an image ---------------- */

/* Which sectors a loader may erase or program. Stage-1 is the root of trust and
 * write-protected; the key/value store owns its own two sectors. Everything else
 * -- stage-2 and the application -- is fair game. Derived from the sector map
 * rather than from hal_bootmap.h so this stays true if the partition moves: what
 * matters is the ownership rule, not the addresses. */
static bool _raw_sector_allowed(uint8_t sector) {
  if (sector > 7u)
    return false;
  if (sector <= 1u)
    return false; /* stage-1, WRP'd */
  if (sector == (uint8_t)PRIMARY_FLASH_SECTOR ||
      sector == (uint8_t)SECONDARY_FLASH_SECTOR)
    return false; /* the KV store's, and it erases them itself */
  return true;
}

/* STM32F4 512K map: four 16K, one 64K, three 128K. */
static uint32_t _sector_base(uint8_t sector) {
  static const uint32_t base[8] = {0x08000000UL, 0x08004000UL, 0x08008000UL,
                                   0x0800C000UL, 0x08010000UL, 0x08020000UL,
                                   0x08040000UL, 0x08060000UL};
  return base[sector & 7u];
}

static uint32_t _sector_size(uint8_t sector) {
  static const uint32_t size[8] = {0x4000UL,  0x4000UL,  0x4000UL,  0x4000UL,
                                   0x10000UL, 0x20000UL, 0x20000UL, 0x20000UL};
  return size[sector & 7u];
}

/* Every sector the range touches must be one the caller owns. Checking the whole
 * range rather than its first address is the point: a write that starts inside
 * the app and runs past its end would otherwise be half-accepted. */
static bool _raw_range_allowed(uint32_t addr, uint32_t len) {
  if (len == 0u)
    return false;
  uint32_t end = addr + len; /* exclusive */
  if (end < addr)
    return false; /* wrapped */
  for (uint8_t s = 0u; s < 8u; s++) {
    uint32_t b = _sector_base(s);
    uint32_t e = b + _sector_size(s);
    bool overlaps = (addr < e) && (end > b);
    if (overlaps && !_raw_sector_allowed(s))
      return false;
  }
  /* and it must lie inside the part at all */
  return addr >= _sector_base(0) && end <= (_sector_base(7) + _sector_size(7));
}

hal_status_t hal_flash_raw_erase_sector(uint8_t sector) {
  if (!_raw_sector_allowed(sector))
    return HAL_ERR_INVALID_ARG;

  _flash_unlock_();
  hal_status_t st = _flash_wait_();
  if (st != HAL_OK) {
    _flash_lock_();
    return st;
  }
  FLASH_CR &= ~FLASH_CR_SNB_Msk;
  FLASH_CR |= ((uint32_t)sector << FLASH_CR_SNB_Pos) & FLASH_CR_SNB_Msk;
  FLASH_CR |= FLASH_CR_SER;
  FLASH_CR |= FLASH_CR_STRT;
  NAVHAL_FLASH_DSB();
  st = _flash_wait_();
  FLASH_CR &= ~FLASH_CR_SER;
  _flash_lock_();
  _flash_cache_flush_();
  return st;
}

hal_status_t hal_flash_raw_program(uint32_t addr, const void *data,
                                   uint32_t len) {
  if (data == NULL)
    return HAL_ERR_INVALID_ARG;
  if ((addr & 1u) != 0u || (len & 1u) != 0u)
    return HAL_ERR_INVALID_ARG; /* half-word granularity */
  if (!_raw_range_allowed(addr, len))
    return HAL_ERR_INVALID_ARG;

  const uint8_t *src = (const uint8_t *)data;
  _flash_unlock_();
  hal_status_t st = _flash_wait_();
  for (uint32_t off = 0u; st == HAL_OK && off < len; off += 2u) {
    /* The source may be unaligned, so the half-word is assembled by byte. */
    uint16_t hw = (uint16_t)((uint16_t)src[off] | ((uint16_t)src[off + 1u] << 8));
    FLASH_CR &= ~FLASH_CR_PSIZE_Msk;
    FLASH_CR |= (0x1UL << FLASH_CR_PSIZE_Pos); /* 16-bit */
    FLASH_CR |= FLASH_CR_PG;
    *(__IO uint16_t *)(addr + off) = hw;
    NAVHAL_FLASH_DSB();
    st = _flash_wait_();
    FLASH_CR &= ~FLASH_CR_PG;
    if (st == HAL_OK && *(__IO uint16_t *)(addr + off) != hw)
      st = HAL_ERR_IO; /* programmed, did not read back */
  }
  _flash_lock_();
  return st;
}

const hal_flash_ops_t _hal_flash_ops = {
    .save = stm32_flash_save,
    .read = stm32_flash_read,
    .del = stm32_flash_delete,
    .erase = stm32_flash_erase,
    .needs_compaction = stm32_flash_needs_compaction,
};
