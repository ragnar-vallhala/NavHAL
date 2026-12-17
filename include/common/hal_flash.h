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
 * @file hal_flash.h
 * @brief Portable HAL interface for Flash key/value storage.
 *
 * @details
 * Standardized Flash API (see @c docs/api_standardization.md). Provides a
 * simple key/value store backed by the on-chip Flash, with wear-levelling
 * compaction between a primary and secondary sector. All functions use the
 * @c hal_flash_ prefix and return ::hal_status_t.
 *
 * @par Key allocation
 * One byte of key space, shared by NavHAL and the application:
 *  - 0x00-0x1F reserved;
 *  - 0x20-0x2F NavHAL. 0x21 is the bootloader's rollback floor (a 4-byte
 *    little-endian version, written only by stage-2); an application may read it
 *    and must not write it, because lowering it defeats rollback protection.
 *    ::hal_boot_rollback_floor (hal_boot.h) is the read-only way to look at it.
 *  - 0x30-0xFF the application.
 *
 * @par Power-fail behaviour
 * A power cut at any point of a save, delete or compaction leaves the store
 * readable, and every key either at the value it had or at the value being
 * written; a key that was not being touched is never lost or changed. That is
 * done by ordering the writes (a record becomes valid in its last step, the one
 * it replaces is deleted only after that, and compaction seals its copy before
 * it erases the original). An interrupted compaction is finished or discarded by
 * the next call into the store, so the first read or save after a cut may erase a
 * sector. This is checked on the host by cutting the power at every flash program
 * and erase of each operation (@c tests/host/test_flash_powerfail.c); it has not
 * been checked on a board.
 *
 * Recovery runs at the start of EVERY operation, reads included, so the first
 * read or save after a cut can erase up to two sectors and stall for that long.
 * Do one store operation at start-up, with nothing armed, so it never happens in
 * flight. The seal on an interrupted compaction is a length and a Fletcher-16
 * checksum: an erase that was cut can leave cells that read as 1 now and as 0
 * later, and what keeps such a copy from being trusted is that checksum, so the
 * guarantee above rests on it and on nothing else. The on-flash format is unchanged: flash written by
 * earlier versions reads correctly, and flash written by this one is read
 * correctly by earlier versions except in the window after a cut that left two
 * valid records of one key, where they return the older.
 */

#ifndef HAL_FLASH_H
#define HAL_FLASH_H

/**
 * @defgroup HAL_FLASH Flash
 * @ingroup HAL_DRIVERS
 * @brief Embedded-flash read / erase / program.
 * @{
 */

#include "common/hal_status.h"
#include "common/hal_types.h"
#include "common/navhal_compiler.h"
#include <stdbool.h>
#include <stdint.h>


#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief On-flash key/value record header.
 */
typedef struct hal_flash_record {
  uint8_t magic;    /**< Record magic marker. */
  uint8_t key;      /**< User key. */
  uint8_t size;     /**< Length of the stored value. */
  uint8_t status;   /**< 0xFF = empty, 0x01 = valid, 0x00 = deleted. */
  uint8_t reserved; /**< Alignment padding. */
  uint8_t crc;      /**< XOR checksum of the value. */
} hal_flash_record_t;

/**
 * @brief Store a value under a key (supersedes any previous value).
 * @param key   User key.
 * @param value Value bytes.
 * @param size  Value length in bytes (non-zero).
 * @return ::HAL_OK, or an error status.
 */
hal_status_t hal_flash_save(uint8_t key, const uint8_t *value, uint8_t size);

/**
 * @brief Read the value stored under a key.
 * @param key   User key.
 * @param value Destination buffer.
 * @param size  Out: number of bytes written to @p value.
 * @return ::HAL_OK, or ::HAL_ERR. The two failures are told apart by @p size:
 *         **@p size == 0 means the key is absent**; **@p size > 0 means a record
 *         was found and its CRC did not match** (@p value holds what was read).
 *         If a power cut left two valid records of one key, the newer is read.
 */
hal_status_t hal_flash_read(uint8_t key, uint8_t *value, uint8_t *size);

/**
 * @brief Delete the value stored under a key.
 * @param key User key.
 * @return ::HAL_OK, or ::HAL_ERR if the key is not found. Every valid record of
 *         the key is deleted, so a stale one a power cut left behind cannot
 *         reappear.
 */
hal_status_t hal_flash_delete(uint8_t key);

/**
 * @brief Erase the entire key/value storage area.
 * @return ::HAL_OK.
 */
hal_status_t hal_flash_erase(void);

/**
 * @brief Report whether the storage area is full and needs compaction.
 * @return true if compaction is needed, false otherwise.
 */
bool hal_flash_needs_compaction(void);

/**
 * @brief Erase one flash sector, by sector number.
 *
 * For a loader writing an image, where the key/value store's notion of "erase"
 * is the wrong shape. Refuses any sector the caller does not own: stage-1,
 * because it is the root of trust and write-protected, and the two sectors the
 * key/value store keeps its records in, because that layer owns them. What is
 * left is stage-2 and the application.
 *
 * Belt and braces behind WRP rather than a replacement for it: a loader bug that
 * aims at stage-1 should surface as a clean error in development instead of a
 * WRP fault in the field.
 *
 * @param sector Sector number, 0..7 on this part.
 * @return ::HAL_OK, ::HAL_ERR_INVALID_ARG for a sector that does not exist or
 *         that the caller may not touch, ::HAL_ERR_TIMEOUT if the controller
 *         never reports the erase finished.
 */
hal_status_t hal_flash_raw_erase_sector(uint8_t sector);

/**
 * @brief Program @p len bytes at @p addr.
 *
 * Same ownership rule as ::hal_flash_raw_erase_sector, applied to the whole
 * range rather than to one address, so a write that starts inside the app and
 * runs off its end is refused before it begins.
 *
 * The target must already be erased; flash bits go one-to-zero only, so
 * programming over existing data silently yields the AND of the two. Half-word
 * granularity, so @p addr and @p len are both even.
 *
 * @return ::HAL_OK, ::HAL_ERR_INVALID_ARG for a NULL buffer, an odd address or
 *         length, or a range the caller does not own, ::HAL_ERR_TIMEOUT if the
 *         controller stops responding, ::HAL_ERR_IO if a programmed half-word
 *         does not read back.
 */
hal_status_t hal_flash_raw_program(uint32_t addr, const void *data, uint32_t len);

/* -------------------------------------------------------------------------- *
 * Deprecated — pre-standardization Flash type names. The status enum is now
 * ::hal_status_t. Retained as a backward-compat alias.
 * -------------------------------------------------------------------------- */
typedef hal_flash_record_t FlashRecord_t
    NAVHAL_DEPRECATED("use hal_flash_record_t");
typedef hal_status_t FlashStatus_t NAVHAL_DEPRECATED("use hal_status_t");
#define FLASH_OK HAL_OK                  /**< @deprecated HAL_OK */
#define FLASH_ERR_NOT_FOUND HAL_ERR      /**< @deprecated HAL_ERR */
#define FLASH_ERR_WRITE HAL_ERR_IO       /**< @deprecated HAL_ERR_IO */
#define FLASH_ERR_ERASE HAL_ERR_IO       /**< @deprecated HAL_ERR_IO */

#ifdef __cplusplus
} /* extern "C" */
#endif

/* Port-specific bits (compat shim with deprecated function names). */
#if NAVHAL_CONFIG_DRV_FLASH
#include "navhal_port_flash.h"
#endif


/** @} */ /* end of group HAL_FLASH */
#endif /* HAL_FLASH_H */
