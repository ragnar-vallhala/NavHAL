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
 * @file hal_boot_floor.c
 * @brief Read-only access to the bootloader's rollback floor in the KV store.
 */

#include "common/hal_boot.h"
#include <stddef.h>
#include <stdint.h>

#if NAVHAL_CONFIG_DRV_FLASH

#include "common/hal_flash.h"

hal_status_t hal_boot_rollback_floor(uint32_t *floor) {
  if (floor == NULL)
    return HAL_ERR_INVALID_ARG;
  *floor = 0u;

  /* hal_flash_read has no capacity argument: it copies the whole stored value, up
   * to 255 bytes. Anything that wrote a longer value at this key (the store does
   * not enforce ownership) must not run off the end of a short buffer. */
  uint8_t buf[255] = {0};
  uint8_t size = 0;
  if (hal_flash_read(HAL_BOOT_KV_KEY_ROLLBACK_FLOOR, buf, &size) != HAL_OK) {
    /* The store's contract: size 0 is "no such key", size > 0 a bad record. */
    return size == 0u ? HAL_OK : HAL_ERR_IO;
  }
  if (size != 4u)
    return HAL_ERR_IO;
  *floor = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
           ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
  return HAL_OK;
}

#endif /* NAVHAL_CONFIG_DRV_FLASH */
