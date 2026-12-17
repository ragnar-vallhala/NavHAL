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
 * @file test_boot_updater.c
 * @brief Host suite for boot/common/updater.c: the frame server both loaders run.
 *
 * The real updater is compiled in. What is stubbed is everything under it: the
 * flash (a RAM array), the image verifier and version (settable), the watchdog
 * and the reset (counted). The transport feeds a scripted byte stream and
 * longjmps out when it runs dry, because updater_serve never returns.
 */
#include "test_boot_updater.h"

#include "common/hal_boot.h"
#include "common/hal_flash.h"
#include "common/hal_reset.h"
#include "common/hal_watchdog.h"
#include "navtest/navtest.h"
#include "updater.h"

#include <setjmp.h>
#include <stdint.h>
#include <string.h>

/* ---- stubs under the updater -------------------------------------------- */

#define PART_BASE 0x08020000u
#define PART_SIZE 0x00060000u
#define FAKE_FLASH_BYTES 1024u

static uint8_t s_flash[FAKE_FLASH_BYTES];
static uint32_t s_erases;
static uint32_t s_programs;
static uint32_t s_resets;
static bool s_image_good;
static uint32_t s_image_version;
static uint32_t s_floor;

hal_status_t hal_flash_raw_erase_sector(uint8_t sector) {
  (void)sector;
  s_erases++;
  memset(s_flash, 0xFF, sizeof s_flash);
  return HAL_OK;
}

hal_status_t hal_flash_raw_program(uint32_t addr, const void *data,
                                   uint32_t len) {
  s_programs++;
  uint32_t off = addr - PART_BASE;
  if (off + len > sizeof s_flash)
    return HAL_ERR;
  memcpy(&s_flash[off], data, len);
  return HAL_OK;
}

hal_status_t hal_watchdog_kick(void) { return HAL_OK; }

/* hal_system_reset is the stub in test_boot_sniffer.c; it counts its own calls.
 * Reset is observed here through the transport instead: the RUN reply is the
 * last thing sent before it. */

static bool stub_verify(uint32_t base, uint32_t max_body) {
  (void)base;
  (void)max_body;
  return s_image_good;
}
static uint32_t stub_version(uint32_t base) {
  (void)base;
  return s_image_version;
}
static uint32_t stub_floor(void) { return s_floor; }
static void stub_fp(uint8_t out[8]) {
  for (uint8_t i = 0; i < 8u; i++)
    out[i] = (uint8_t)(0xA0u + i);
}

static const uint8_t s_sectors[] = {5u, 6u, 7u};

static updater_target_t target(void) {
  updater_target_t t = {
      .base = PART_BASE,
      .size = PART_SIZE,
      .max_body = PART_SIZE - 512u,
      .sectors = s_sectors,
      .sector_count = 3u,
      .verify = stub_verify,
      .version = stub_version,
      .floor_get = stub_floor,
      .key_fp = stub_fp,
      .stage = 2u,
      .board_id = 0u,
      .loader_version = 0x00040003u,
  };
  return t;
}

/* ---- scripted transport ------------------------------------------------- */

static uint8_t s_in[4096];
static uint32_t s_in_len, s_in_pos;
static uint8_t s_out[4096];
static uint32_t s_out_len;
static jmp_buf s_done;

static bool t_get(uint8_t *out) {
  if (s_in_pos >= s_in_len)
    longjmp(s_done, 1);
  *out = s_in[s_in_pos++];
  return true;
}
static void t_put(uint8_t b) {
  if (s_out_len < sizeof s_out)
    s_out[s_out_len++] = b;
}
static const recovery_transport_t s_t = {.get = t_get, .put = t_put};

static uint32_t crc32_mpeg2(uint32_t crc, const uint8_t *d, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    crc ^= (uint32_t)d[i] << 24;
    for (int b = 0; b < 8; b++)
      crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
  }
  return crc;
}

static void reset_world(void) {
  memset(s_flash, 0xFF, sizeof s_flash);
  s_erases = s_programs = s_resets = 0u;
  s_image_good = false;
  s_image_version = 0u;
  s_floor = 0u;
  s_in_len = s_in_pos = s_out_len = 0u;
}

static void queue(const uint8_t *b, uint32_t n) {
  memcpy(&s_in[s_in_len], b, n);
  s_in_len += n;
}

/* Append one well-formed frame to the input. */
static void queue_frame(uint8_t cmd, const uint8_t *payload, uint16_t len) {
  uint8_t head[5] = {'N', 'H', cmd, (uint8_t)len, (uint8_t)(len >> 8)};
  queue(head, 5);
  if (len)
    queue(payload, len);
  uint32_t crc = crc32_mpeg2(0xFFFFFFFFu, &head[2], 3);
  crc = crc32_mpeg2(crc, payload, len);
  uint8_t c[4] = {(uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16),
                  (uint8_t)(crc >> 24)};
  queue(c, 4);
}

static void queue_write(uint32_t off, const uint8_t *data, uint16_t n) {
  uint8_t p[4 + RECOVERY_CHUNK];
  p[0] = (uint8_t)off;
  p[1] = (uint8_t)(off >> 8);
  p[2] = (uint8_t)(off >> 16);
  p[3] = (uint8_t)(off >> 24);
  memcpy(&p[4], data, n);
  queue_frame(RECOVERY_CMD_WRITE, p, (uint16_t)(4u + n));
}

static void run_server(void) {
  updater_target_t t = target();
  if (setjmp(s_done) == 0)
    updater_serve(&s_t, &t);
}

static uint32_t le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

/* ---- reply parsing ------------------------------------------------------- */

typedef struct {
  uint8_t status, code, cmd;
  uint16_t len;
  const uint8_t *data;
} reply_t;

/* Find the i-th reply in the output and check its framing and CRC. */
static reply_t reply_at(unsigned i) {
  reply_t r = {0};
  uint32_t pos = 0;
  for (unsigned k = 0; pos + 11u <= s_out_len; k++) {
    TEST_ASSERT_EQUAL_UINT32('N', s_out[pos]);
    TEST_ASSERT_EQUAL_UINT32('H', s_out[pos + 1]);
    uint16_t len = (uint16_t)(s_out[pos + 5] | (s_out[pos + 6] << 8));
    TEST_ASSERT_TRUE(pos + 7u + len + 4u <= s_out_len);
    if (k == i) {
      uint32_t crc = crc32_mpeg2(0xFFFFFFFFu, &s_out[pos + 2], 5u + len);
      TEST_ASSERT_EQUAL_UINT32(crc, le32(&s_out[pos + 7u + len]));
      r.status = s_out[pos + 2];
      r.code = s_out[pos + 3];
      r.cmd = s_out[pos + 4];
      r.len = len;
      r.data = &s_out[pos + 7];
      return r;
    }
    pos += 7u + len + 4u;
  }
  TEST_ASSERT_TRUE(0); /* fewer replies than asked for */
  return r;
}

/* ---- tests -------------------------------------------------------------- */

NAVTEST_CASE_DECL(test_updater_info_reports_the_target_and_the_image);
NAVTEST_CASE_DECL(test_updater_info_answers_with_an_invalid_image);
NAVTEST_CASE_DECL(test_updater_info_flags_an_image_below_the_floor);
NAVTEST_CASE_DECL(test_updater_set_floor_command_is_gone);
NAVTEST_CASE_DECL(test_updater_refuses_a_write_before_an_erase);
NAVTEST_CASE_DECL(test_updater_writes_are_strictly_sequential);
NAVTEST_CASE_DECL(test_updater_a_replayed_write_is_refused_not_applied);
NAVTEST_CASE_DECL(test_updater_status_gives_the_resume_point_and_a_matching_crc);
NAVTEST_CASE_DECL(test_updater_erase_restarts_the_transfer);
NAVTEST_CASE_DECL(test_updater_run_refuses_an_image_that_does_not_verify);
NAVTEST_CASE_DECL(test_updater_bad_frame_crc_is_a_nak_not_a_stop);
NAVTEST_CASE_DECL(test_updater_reply_echoes_the_command);

void test_updater_info_reports_the_target_and_the_image(void) {
  reset_world();
  s_image_good = true;
  s_image_version = 7u;
  s_floor = 6u;
  queue_frame(RECOVERY_CMD_INFO, NULL, 0);
  run_server();

  reply_t r = reply_at(0);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ACK, r.status);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_VERSION, r.code);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_CMD_INFO, r.cmd);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_INFO_LEN, r.len);
  const uint8_t *d = r.data;
  TEST_ASSERT_EQUAL_UINT32(2u, d[0]);                     /* stage */
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_IMG_OK, d[1]);        /* image state */
  TEST_ASSERT_EQUAL_UINT32(PART_BASE, le32(&d[4]));
  TEST_ASSERT_EQUAL_UINT32(PART_SIZE, le32(&d[8]));
  TEST_ASSERT_EQUAL_UINT32(PART_SIZE - 512u, le32(&d[12]));
  TEST_ASSERT_EQUAL_UINT32(0x00040003u, le32(&d[16]));
  TEST_ASSERT_EQUAL_UINT32(7u, le32(&d[20]));             /* installed */
  TEST_ASSERT_EQUAL_UINT32(6u, le32(&d[24]));             /* floor */
  TEST_ASSERT_EQUAL_UINT32(0xA0u, d[28]);                 /* key fingerprint */
  TEST_ASSERT_EQUAL_UINT32(0xA7u, d[35]);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_CHUNK, (uint32_t)d[36] | ((uint32_t)d[37] << 8));
}

void test_updater_info_answers_with_an_invalid_image(void) {
  reset_world();
  s_image_good = false;
  s_image_version = 99u; /* must not leak: the header of a bad image is noise */
  queue_frame(RECOVERY_CMD_INFO, NULL, 0);
  run_server();

  reply_t r = reply_at(0);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ACK, r.status);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_IMG_INVALID, r.data[1]);
  TEST_ASSERT_EQUAL_UINT32(0u, le32(&r.data[20]));
}

void test_updater_info_flags_an_image_below_the_floor(void) {
  reset_world();
  s_image_good = true;
  s_image_version = 5u;
  s_floor = 6u;
  queue_frame(RECOVERY_CMD_INFO, NULL, 0);
  run_server();
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_IMG_OLD, reply_at(0).data[1]);
}

void test_updater_set_floor_command_is_gone(void) {
  reset_world();
  s_floor = 3u;
  const uint8_t p[4] = {0xFF, 0xFF, 0xFF, 0xFF};
  queue_frame('F', p, 4);
  run_server();

  reply_t r = reply_at(0);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_NAK, r.status);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ERR_CMD, r.code);
  TEST_ASSERT_EQUAL_UINT32('F', r.cmd);
  TEST_ASSERT_EQUAL_UINT32(3u, s_floor);
}

void test_updater_refuses_a_write_before_an_erase(void) {
  reset_world();
  const uint8_t data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  queue_write(0u, data, 8);
  run_server();
  reply_t r = reply_at(0);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_NAK, r.status);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ERR_NOT_ERASED, r.code);
  TEST_ASSERT_EQUAL_UINT32(0u, s_programs);
}

void test_updater_writes_are_strictly_sequential(void) {
  reset_world();
  uint8_t data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  queue_frame(RECOVERY_CMD_ERASE, NULL, 0);
  queue_write(0u, data, 8);
  queue_write(16u, data, 8); /* skips 8..15 */
  queue_write(8u, data, 8);  /* the right one */
  run_server();

  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ACK, reply_at(0).status); /* erase */
  reply_t w0 = reply_at(1);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ACK, w0.status);
  TEST_ASSERT_EQUAL_UINT32(8u, le32(w0.data)); /* next_off */
  reply_t skip = reply_at(2);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_NAK, skip.status);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ERR_ORDER, skip.code);
  reply_t w1 = reply_at(3);
  TEST_ASSERT_EQUAL_UINT32(16u, le32(w1.data));
  TEST_ASSERT_EQUAL_UINT32(2u, s_programs); /* the skip wrote nothing */
}

void test_updater_a_replayed_write_is_refused_not_applied(void) {
  reset_world();
  const uint8_t a[4] = {1, 2, 3, 4};
  const uint8_t b[4] = {9, 9, 9, 9};
  queue_frame(RECOVERY_CMD_ERASE, NULL, 0);
  queue_write(0u, a, 4);
  queue_write(0u, b, 4); /* a host retrying a write whose ack it lost */
  run_server();

  reply_t r = reply_at(2);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_NAK, r.status);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ERR_ORDER, r.code);
  TEST_ASSERT_EQUAL_UINT32(1u, s_programs);
  TEST_ASSERT_EQUAL_UINT32(1u, s_flash[0]); /* the first write stands */
}

void test_updater_status_gives_the_resume_point_and_a_matching_crc(void) {
  reset_world();
  uint8_t data[12];
  for (uint8_t i = 0; i < sizeof data; i++)
    data[i] = (uint8_t)(i * 7u + 1u);
  queue_frame(RECOVERY_CMD_STATUS, NULL, 0); /* idle */
  queue_frame(RECOVERY_CMD_ERASE, NULL, 0);
  queue_frame(RECOVERY_CMD_STATUS, NULL, 0); /* erased */
  queue_write(0u, data, 12);
  queue_frame(RECOVERY_CMD_STATUS, NULL, 0); /* writing */
  run_server();

  reply_t idle = reply_at(0), erased = reply_at(2), writing = reply_at(4);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_STATUS_LEN, idle.len);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ST_IDLE, idle.data[0]);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ST_ERASED, erased.data[0]);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ST_WRITING, writing.data[0]);
  TEST_ASSERT_EQUAL_UINT32(12u, le32(&writing.data[4]));
  TEST_ASSERT_EQUAL_UINT32(crc32_mpeg2(0xFFFFFFFFu, data, 12),
                           le32(&writing.data[8]));
}

void test_updater_erase_restarts_the_transfer(void) {
  reset_world();
  const uint8_t a[4] = {1, 2, 3, 4};
  queue_frame(RECOVERY_CMD_ERASE, NULL, 0);
  queue_write(0u, a, 4);
  queue_frame(RECOVERY_CMD_ERASE, NULL, 0);
  queue_write(0u, a, 4); /* offset 0 is valid again after a fresh erase */
  run_server();
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ACK, reply_at(3).status);
  TEST_ASSERT_EQUAL_UINT32(6u, s_erases);
  TEST_ASSERT_EQUAL_UINT32(2u, s_programs);
}

void test_updater_run_refuses_an_image_that_does_not_verify(void) {
  reset_world();
  s_image_good = false;
  queue_frame(RECOVERY_CMD_RUN, NULL, 0);
  run_server();
  reply_t r = reply_at(0);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_NAK, r.status);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ERR_VERIFY, r.code);
}

void test_updater_bad_frame_crc_is_a_nak_not_a_stop(void) {
  reset_world();
  /* A frame whose CRC is wrong, then a good INFO: the server must answer both. */
  const uint8_t bad[] = {'N', 'H', RECOVERY_CMD_INFO, 0, 0, 1, 2, 3, 4};
  queue(bad, sizeof bad);
  queue_frame(RECOVERY_CMD_INFO, NULL, 0);
  run_server();
  reply_t r0 = reply_at(0);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_NAK, r0.status);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ERR_CRC, r0.code);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_ACK, reply_at(1).status);
}

void test_updater_reply_echoes_the_command(void) {
  reset_world();
  queue_frame(RECOVERY_CMD_STATUS, NULL, 0);
  queue_frame(RECOVERY_CMD_INFO, NULL, 0);
  queue_frame(RECOVERY_CMD_VERIFY, NULL, 0);
  run_server();
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_CMD_STATUS, reply_at(0).cmd);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_CMD_INFO, reply_at(1).cmd);
  TEST_ASSERT_EQUAL_UINT32(RECOVERY_CMD_VERIFY, reply_at(2).cmd);
}

static const navtest_case_t boot_updater_cases[] = {
    NAVTEST_CASE(test_updater_info_reports_the_target_and_the_image),
    NAVTEST_CASE(test_updater_info_answers_with_an_invalid_image),
    NAVTEST_CASE(test_updater_info_flags_an_image_below_the_floor),
    NAVTEST_CASE(test_updater_set_floor_command_is_gone),
    NAVTEST_CASE(test_updater_refuses_a_write_before_an_erase),
    NAVTEST_CASE(test_updater_writes_are_strictly_sequential),
    NAVTEST_CASE(test_updater_a_replayed_write_is_refused_not_applied),
    NAVTEST_CASE(test_updater_status_gives_the_resume_point_and_a_matching_crc),
    NAVTEST_CASE(test_updater_erase_restarts_the_transfer),
    NAVTEST_CASE(test_updater_run_refuses_an_image_that_does_not_verify),
    NAVTEST_CASE(test_updater_bad_frame_crc_is_a_nak_not_a_stop),
    NAVTEST_CASE(test_updater_reply_echoes_the_command),
};

const navtest_suite_t test_boot_updater_suite = {
    .name = "BOOT UPDATER (host)",
    .cases = boot_updater_cases,
    .count = sizeof(boot_updater_cases) / sizeof(boot_updater_cases[0]),
    .between = NULL,
};
