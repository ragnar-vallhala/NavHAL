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
 * @file usb_cdc_str.h
 * @brief The one string-copy rule the USB CDC product name follows.
 *
 * Header-only and free of any register access, so the host suite can run it: the
 * driver itself cannot be linked there.
 */
#ifndef INTERNAL_USB_CDC_STR_H
#define INTERNAL_USB_CDC_STR_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Copy @p src into @p dst only if the whole string fits.
 *
 * The length is measured before anything is written, so a refused string leaves
 * @p dst exactly as it was. Copying first and checking after would overwrite the
 * old value with a truncated one and then report failure.
 *
 * @param dst  Destination buffer of @p cap + 1 bytes.
 * @param cap  Most characters, not counting the terminator.
 * @param src  Source string.
 * @return true if copied; false if @p src is NULL, empty or longer than @p cap.
 */
static inline bool usb_cdc_str_set(char *dst, uint32_t cap, const char *src) {
  if (src == (const char *)0 || src[0] == '\0')
    return false;
  uint32_t n = 0;
  while (src[n] != '\0') {
    if (n == cap)
      return false;
    n++;
  }
  for (uint32_t i = 0; i < n; i++)
    dst[i] = src[i];
  dst[n] = '\0';
  return true;
}

#endif /* INTERNAL_USB_CDC_STR_H */
