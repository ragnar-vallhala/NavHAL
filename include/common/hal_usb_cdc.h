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
 * @file hal_usb_cdc.h
 * @brief Portable HAL interface for a USB CDC-ACM virtual serial port.
 *
 * @details
 * The target enumerates as a USB full-speed CDC-ACM device — a virtual COM
 * port (`/dev/ttyACM0` on Linux, a COM port on Windows). There is one such
 * device per target, so — like @ref HAL_SDIO — the functions take no instance id.
 *
 * Receive is interrupt-driven into an internal ring buffer: ::hal_usb_cdc_read
 * never blocks and returns what has arrived so far. Transmit copies into the
 * peripheral's TX FIFO and waits for the host to collect the previous packet,
 * with a bounded spin so an un-drained port cannot hang the caller forever.
 *
 * The host controls the line: nothing is sent until the port has been opened
 * (::hal_usb_cdc_connected). The reported baud rate, parity and stop bits of a
 * CDC port are cosmetic — there is no real UART behind them — so the requested
 * line coding is accepted and ignored.
 *
 * The whole API compiles only when @c NAVHAL_CONFIG_DRV_USB_CDC is set.
 *
 * ### Typical usage
 * @code
 * hal_usb_cdc_init();
 * while (!hal_usb_cdc_connected()) { }
 * hal_usb_cdc_write_string("hello over USB\r\n");
 *
 * uint8_t buf[64];
 * uint16_t n = hal_usb_cdc_read(buf, sizeof(buf));
 * if (n)
 *   hal_usb_cdc_write(buf, n);   // echo
 * @endcode
 */

#ifndef HAL_USB_CDC_H
#define HAL_USB_CDC_H

/**
 * @defgroup HAL_USB_CDC UsbCdc
 * @ingroup HAL_DRIVERS
 * @brief USB CDC-ACM virtual serial port (device side).
 * @{
 */

#include "common/hal_config.h"
#include "common/hal_status.h"
#include "common/navhal_compiler.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if NAVHAL_CONFIG_DRV_USB_CDC

/** @brief Bulk endpoint packet size (USB full speed). */
#define HAL_USB_CDC_PACKET_SIZE 64

/** @name Control lines the host drives (SET_CONTROL_LINE_STATE)
 *  @{ */
#define HAL_USB_CDC_LINE_DTR (1U << 0) /**< Host opened the port. */
#define HAL_USB_CDC_LINE_RTS (1U << 1) /**< Host is ready to receive. */
/** @} */

/** @name Serial-state bits reported to the host (CDC PSTN 1.2 §6.5.4)
 *  @{ */
#define HAL_USB_CDC_STATE_DCD (1U << 0)     /**< Carrier detect. */
#define HAL_USB_CDC_STATE_DSR (1U << 1)     /**< Data set ready. */
#define HAL_USB_CDC_STATE_BREAK (1U << 2)   /**< Break received. */
#define HAL_USB_CDC_STATE_RING (1U << 3)    /**< Ring signal. */
#define HAL_USB_CDC_STATE_FRAMING (1U << 4) /**< Framing error. */
#define HAL_USB_CDC_STATE_PARITY (1U << 5)  /**< Parity error. */
#define HAL_USB_CDC_STATE_OVERRUN (1U << 6) /**< Receive overrun. */
/** @} */

/**
 * @brief Line settings the host asked for.
 *
 * Cosmetic for a pure virtual port, but a bridge to a real UART should apply
 * them so the far end matches what the host thinks it opened.
 */
typedef struct {
  uint32_t baudrate;  /**< Bits per second. */
  uint8_t stop_bits;  /**< 0 = 1 stop bit, 1 = 1.5, 2 = 2. */
  uint8_t parity;     /**< 0 none, 1 odd, 2 even, 3 mark, 4 space. */
  uint8_t data_bits;  /**< 5, 6, 7, 8 or 16. */
} hal_usb_cdc_line_coding_t;

/**
 * @brief Called from interrupt context when bytes arrive.
 *
 * @param data Received bytes (valid only for the duration of the call).
 * @param len  Number of bytes.
 *
 * Bytes handed to the callback are *not* also queued for ::hal_usb_cdc_read.
 */
typedef void (*hal_usb_cdc_rx_callback_t)(const uint8_t *data, uint16_t len);

/**
 * @brief Bring up the USB device core and attach to the bus.
 *
 * Configures the OTG_FS pins (PA11/PA12), resets and initializes the core in
 * device mode, and releases the D+ pull-up. Enumeration then proceeds in the
 * background from the OTG_FS interrupt; poll ::hal_usb_cdc_connected for it.
 *
 * @return ::HAL_OK, or ::HAL_ERR_NOT_INITIALIZED when the 48 MHz USB clock is
 *         not running (RCC PLL Q output must be exactly 48 MHz), or
 *         ::HAL_ERR_TIMEOUT if the core never leaves reset.
 */
hal_status_t hal_usb_cdc_init(void);

/**
 * @brief Set the iProduct string the device enumerates with.
 *
 * Call before ::hal_usb_cdc_init; after it the host may already have read the old
 * string, so the call is refused with @c HAL_ERR_BUSY. At most 30 characters.
 * The default is "NavHAL USB CDC". A bootloader stage uses this to present
 * itself as the loader rather than as the application.
 *
 * On STM32F4 the iSerialNumber is derived from the part's 96-bit unique id
 * ("NH-" and 24 hex digits), so each board has its own serial.
 *
 * @param name Product string, non-empty.
 * @return @c HAL_OK, @c HAL_ERR_INVALID_ARG for NULL, empty or over-long,
 *         @c HAL_ERR_BUSY once init has run.
 */
hal_status_t hal_usb_cdc_set_product(const char *name);

/**
 * @brief Detach from the bus and power the transceiver down.
 * @return ::HAL_OK.
 */
hal_status_t hal_usb_cdc_deinit(void);

/**
 * @brief Whether a host has enumerated the device and opened the port.
 * @return true once the device is configured and the host has asserted DTR.
 *
 * This is the "can I talk to someone" question, and the right one for a console
 * or an echo loop: a board plugged into a powered hub with nothing reading the
 * port is enumerated but not listened to. For "is a host there at all", which is
 * what a bootloader asks before deciding whether to wait, see
 * ::hal_usb_cdc_enumerated.
 */
bool hal_usb_cdc_connected(void);

/**
 * @brief Whether enumeration has finished -- a host is present and the device is
 *        configured, whether or not anything has opened the port.
 *
 * Separate from ::hal_usb_cdc_connected because the two answer different
 * questions and a bootloader needs this one. DTR arrives only when an
 * application opens the port, so a loader waiting for @c connected would wait
 * out its whole window on a board plugged into a charger, and a window long
 * enough for someone to start a terminal would delay every boot by seconds.
 * Enumeration needs no application at all and completes in a few hundred
 * milliseconds.
 *
 * @return true when the host has set a configuration and the device is not
 *         suspended.
 */
bool hal_usb_cdc_enumerated(void);

/**
 * @brief Send a byte buffer to the host.
 *
 * Blocks until the data has been handed to the USB core, up to an internal
 * timeout. A transfer whose length is a multiple of ::HAL_USB_CDC_PACKET_SIZE
 * is terminated with a zero-length packet, so the host sees the write boundary.
 *
 * @param data   Source buffer.
 * @param length Number of bytes.
 * @return ::HAL_OK, ::HAL_ERR_INVALID_ARG on a NULL buffer,
 *         ::HAL_ERR_NOT_INITIALIZED if the port is not open, or
 *         ::HAL_ERR_TIMEOUT if the host stopped collecting data.
 */
hal_status_t hal_usb_cdc_write(const uint8_t *data, uint16_t length);

/** @brief Send a null-terminated string. */
hal_status_t hal_usb_cdc_write_string(const char *s);

/**
 * @brief Take received bytes from the RX ring buffer (never blocks).
 * @param buffer Destination.
 * @param maxlen Capacity of @p buffer.
 * @return Number of bytes copied; 0 when nothing has arrived.
 */
uint16_t hal_usb_cdc_read(uint8_t *buffer, uint16_t maxlen);

/** @brief Number of bytes waiting in the RX ring buffer. */
uint16_t hal_usb_cdc_available(void);

/**
 * @brief Attach the receive callback.
 *
 * Received bytes go to @p cb from interrupt context instead of being queued for
 * ::hal_usb_cdc_read -- it takes the stream over rather than tapping it, so a
 * caller that also wants to read must forward from its own callback.
 *
 * @param cb Non-NULL; use ::hal_usb_cdc_detach_rx_callback to clear and go back
 *           to the ring buffer.
 * @return ::HAL_OK, or ::HAL_ERR_INVALID_ARG for a NULL callback.
 */
hal_status_t hal_usb_cdc_attach_rx_callback(hal_usb_cdc_rx_callback_t cb);

/** @brief Clear the receive callback. @return ::HAL_OK. */
hal_status_t hal_usb_cdc_detach_rx_callback(void);

/** @deprecated Use ::hal_usb_cdc_attach_rx_callback / ::hal_usb_cdc_detach_rx_callback. */
NAVHAL_DEPRECATED("use hal_usb_cdc_attach_rx_callback")
static inline hal_status_t hal_usb_cdc_set_rx_callback(hal_usb_cdc_rx_callback_t cb) {
  return (cb == NULL) ? hal_usb_cdc_detach_rx_callback()
                      : hal_usb_cdc_attach_rx_callback(cb);
}

/**
 * @brief Baud rate the host last asked for (cosmetic — see the file notes).
 * @return Baud rate in bits per second; 115200 until the host sets one.
 */
uint32_t hal_usb_cdc_get_baudrate(void);

/**
 * @brief Full line settings the host last asked for.
 * @param out Destination; must not be NULL.
 * @return ::HAL_OK, or ::HAL_ERR_INVALID_ARG for a NULL pointer.
 */
hal_status_t hal_usb_cdc_get_line_coding(hal_usb_cdc_line_coding_t *out);

/**
 * @brief Control lines the host is asserting.
 * @return Bitwise OR of ::HAL_USB_CDC_LINE_DTR and ::HAL_USB_CDC_LINE_RTS.
 */
uint8_t hal_usb_cdc_get_line_state(void);

/**
 * @brief Break the host has asked the port to send.
 *
 * A bridge to a real UART should drive its TX line low for this long. The value
 * stands until the host changes it.
 *
 * @return Duration in milliseconds; 0 = no break, 0xFFFF = until revoked.
 */
uint16_t hal_usb_cdc_get_break_ms(void);

/**
 * @brief Report serial-line state to the host over the notification endpoint.
 *
 * This is how a device tells the host about carrier, break, and receive errors
 * — a virtual port has no wires to carry them.
 *
 * @param state Bitwise OR of the @c HAL_USB_CDC_STATE_* bits.
 * @return ::HAL_OK, ::HAL_ERR_NOT_INITIALIZED if the host has not configured
 *         the device, or ::HAL_ERR_TIMEOUT if it stopped polling the endpoint.
 */
hal_status_t hal_usb_cdc_notify_serial_state(uint16_t state);

#endif /* NAVHAL_CONFIG_DRV_USB_CDC */

#ifdef __cplusplus
} /* extern "C" */
#endif

/** @} */ /* end of group HAL_USB_CDC */
#endif /* HAL_USB_CDC_H */
