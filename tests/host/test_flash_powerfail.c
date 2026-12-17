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
 * @file test_flash_powerfail.c
 * @brief Power-cut tests for the key/value store (flash.c).
 *
 * flash.c is built with NAVHAL_HOST_FLASH_SIM, which sends its two flash-changing
 * primitives (program a half-word, erase a sector) here. This file models them the
 * way the part behaves -- a program can only clear bits -- and can stop the power
 * at the Nth primitive in three ways: before it takes effect, or part-way through
 * it with either of two interleaved sets of bits cleared (an interrupted erase
 * leaves half the sector erased, from either end).
 *
 * Each scenario builds a state, then for EVERY primitive of one operation and
 * every way of interrupting it: restores the state, cuts the power there, "boots",
 * and checks what a caller would see: every key the operation was not touching
 * still reads back intact, and the key it was touching is its old value or its new
 * one, never absent and never corrupt. The nested scenario cuts the power again
 * inside the recovery the first cut made necessary.
 */

#include "host_mmio.h"
#include "navhal_port_flash.h"
#include "family/flash_reg.h"
#include "common/hal_boot.h"
#include "navtest/navtest.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- The simulated flash primitives ------------------------------------- */

/* CUT_DAMAGE: an erase cut so that the head of the sector is merely disturbed --
 * two bytes of the first value read as 0xFF -- while its structure stays whole.
 * That is the case only a checksum catches; for a program it is the same as NONE. */
enum { CUT_NONE = 0, CUT_PARTIAL_A = 1, CUT_PARTIAL_B = 2, CUT_DAMAGE = 3, CUT_MODES = 4 };

static struct {
  uint32_t step;    /* primitives performed so far */
  uint32_t cut_at;  /* 1-based primitive to interrupt; 0 = never */
  int mode;
  int dead;         /* power is gone: every later primitive does nothing */
  uint32_t erases;  /* completed or attempted erases, to spot a compaction */
  uint32_t erase_step[8]; /* the step number of each erase since sim_arm */
  uint32_t n_erase;
  uint32_t illegal; /* programs that asked for a bit to go from 0 to 1 */
} sim;

static void sim_arm(uint32_t cut_at, int mode) {
  sim.step = 0;
  sim.cut_at = cut_at;
  sim.mode = mode;
  sim.dead = 0;
  sim.n_erase = 0;
}

static void sim_boot(void) { sim_arm(0, CUT_NONE); }

void navhal_sim_flash_program_half(uint32_t addr, uint16_t data) {
  if (sim.dead)
    return;
  volatile uint16_t *hw = (volatile uint16_t *)(uintptr_t)addr;
  uint16_t old = *hw;
  if ((uint16_t)(data & ~old) != 0u)
    sim.illegal++;
  sim.step++;
  if (sim.cut_at != 0u && sim.step == sim.cut_at) {
    sim.dead = 1;
    if (sim.mode == CUT_PARTIAL_A)
      *hw = (uint16_t)(old & (data | 0x5555u));
    else if (sim.mode == CUT_PARTIAL_B)
      *hw = (uint16_t)(old & (data | 0xAAAAu));
    return; /* CUT_NONE: the program never happened */
  }
  *hw = (uint16_t)(old & data);
}

void navhal_sim_flash_erase_sector(uint8_t sector) {
  if (sim.dead)
    return;
  uint32_t start, end;
  if (sector == (uint8_t)PRIMARY_FLASH_SECTOR) {
    start = (uint32_t)FLASH_PRIMARY_STORAGE_START;
    end = (uint32_t)FLASH_PRIMARY_STORAGE_END;
  } else if (sector == (uint8_t)SECONDARY_FLASH_SECTOR) {
    start = (uint32_t)FLASH_SECONDARY_STORAGE_START;
    end = (uint32_t)FLASH_SECONDARY_STORAGE_END;
  } else {
    return;
  }
  sim.step++;
  sim.erases++;
  if (sim.n_erase < 8u)
    sim.erase_step[sim.n_erase++] = sim.step;
  uint8_t *base = (uint8_t *)(uintptr_t)start;
  uint32_t len = end - start;
  if (sim.cut_at != 0u && sim.step == sim.cut_at) {
    sim.dead = 1;
    if (sim.mode == CUT_PARTIAL_A)
      memset(base, 0xFF, len / 2u);
    else if (sim.mode == CUT_PARTIAL_B)
      memset(base + len / 2u, 0xFF, len - len / 2u);
    else if (sim.mode == CUT_DAMAGE)
      memset(base + 6u, 0xFF, 2u);
    return;
  }
  memset(base, 0xFF, len);
}

/* ---- Helpers ------------------------------------------------------------ */

#define PSZ ((uint32_t)(FLASH_PRIMARY_STORAGE_END - FLASH_PRIMARY_STORAGE_START))
#define SSZ ((uint32_t)(FLASH_SECONDARY_STORAGE_END - FLASH_SECONDARY_STORAGE_START))

static uint8_t snap_p[0x40000];
static uint8_t snap_s[0x40000];

static void snap_take(void) {
  memcpy(snap_p, (void *)(uintptr_t)FLASH_PRIMARY_STORAGE_START, PSZ);
  memcpy(snap_s, (void *)(uintptr_t)FLASH_SECONDARY_STORAGE_START, SSZ);
}

static void snap_restore(void) {
  memcpy((void *)(uintptr_t)FLASH_PRIMARY_STORAGE_START, snap_p, PSZ);
  memcpy((void *)(uintptr_t)FLASH_SECONDARY_STORAGE_START, snap_s, SSZ);
}

typedef struct {
  uint8_t key;
  uint8_t len;
  uint8_t val[8];
} kv_t;

static void put(const kv_t *e) {
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK,
                           (uint32_t)hal_flash_save(e->key, e->val, e->len));
}

/* 0 when `e` reads back exactly; else a code saying how it did not. */
static int reads_as(const kv_t *e) {
  uint8_t buf[256] = {0};
  uint8_t sz = 0;
  if (hal_flash_read(e->key, buf, &sz) != HAL_OK)
    return sz == 0 ? 1 : 2; /* 1 absent, 2 corrupt */
  if (sz != e->len || memcmp(buf, e->val, e->len) != 0)
    return 3; /* some other value */
  return 0;
}

static const kv_t A = {0x30, 4, {1, 2, 3, 4}};
static const kv_t B = {0x31, 6, {5, 6, 7, 8, 9, 10}};
static const kv_t C = {0x32, 2, {0xAA, 0xBB}};
static const kv_t X_OLD = {0x40, 4, {0x11, 0x12, 0x13, 0x14}};
static const kv_t X_NEW = {0x40, 4, {0x21, 0x22, 0x23, 0x24}};
static const kv_t X5_OLD = {0x41, 5, {1, 1, 1, 1, 1}};
static const kv_t X5_NEW = {0x41, 5, {2, 2, 2, 2, 2}};

static unsigned g_fail;
static void fail(const char *scenario, uint32_t step, int mode, const char *what,
                 int code) {
  if (g_fail < 12u)
    printf("    POWERFAIL %s: cut at primitive %u (mode %d): %s (%d)\n", scenario,
           (unsigned)step, mode, what, code);
  g_fail++;
}

/* After a cut and a boot: the untouched keys are intact, and the key under test
 * is its old value or its new one. */
static void check_after(const char *scenario, uint32_t step, int mode,
                        const kv_t *untouched, unsigned n, const kv_t *old_v,
                        const kv_t *new_v) {
  for (unsigned i = 0; i < n; i++) {
    int r = reads_as(&untouched[i]);
    if (r != 0)
      fail(scenario, step, mode, "an untouched key lost or changed", r);
  }
  if (old_v != NULL) {
    int ro = reads_as(old_v);
    int rn = new_v != NULL ? reads_as(new_v) : 1;
    if (ro != 0 && rn != 0)
      fail(scenario, step, mode, "the key under test is neither old nor new",
           ro * 10 + rn);
  }
  if (sim.illegal != 0u)
    fail(scenario, step, mode, "a program tried to set a cleared bit", (int)sim.illegal);
}

/* The store still works afterwards: a new key can be saved and read, and the same
 * key replaced. */
static void check_usable(const char *scenario, uint32_t step, int mode) {
  const kv_t z1 = {0x77, 3, {9, 8, 7}};
  const kv_t z2 = {0x77, 3, {6, 5, 4}};
  if (hal_flash_save(z1.key, z1.val, z1.len) != HAL_OK || reads_as(&z1) != 0)
    fail(scenario, step, mode, "store unusable after the cut (save)", 0);
  if (hal_flash_save(z2.key, z2.val, z2.len) != HAL_OK || reads_as(&z2) != 0)
    fail(scenario, step, mode, "store unusable after the cut (replace)", 0);
}

typedef void (*op_fn)(void);

/* Run `op` with the power cut at each primitive and in each mode. `untouched`
 * and old/new are what to hold the result to. */
static unsigned sweep(const char *name, op_fn op, const kv_t *untouched, unsigned n,
                      const kv_t *old_v, const kv_t *new_v) {
  /* Dry run: how many primitives does the operation take? */
  snap_restore();
  sim_boot();
  op();
  uint32_t total = sim.step;
  unsigned cases = 0;
  for (uint32_t cut = 1; cut <= total; cut++) {
    for (int mode = CUT_NONE; mode < CUT_MODES; mode++) {
      snap_restore();
      sim.illegal = 0;
      sim_arm(cut, mode);
      op();
      sim_boot(); /* power back */
      check_after(name, cut, mode, untouched, n, old_v, new_v);
      check_usable(name, cut, mode);
      cases++;
    }
  }
  return cases;
}

/* ---- Scenarios ---------------------------------------------------------- */

static void op_replace_x(void) { (void)hal_flash_save(X_NEW.key, X_NEW.val, X_NEW.len); }
static void op_replace_x5(void) {
  (void)hal_flash_save(X5_NEW.key, X5_NEW.val, X5_NEW.len);
}
static void op_delete_b(void) { (void)hal_flash_delete(B.key); }
static void op_save_fresh(void) { (void)hal_flash_save(X_NEW.key, X_NEW.val, X_NEW.len); }

static const kv_t CHURN = {0x50, 8, {0xC0, 0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7}};
static kv_t g_churn_last;
static void op_churn(void) {
  (void)hal_flash_save(g_churn_last.key, g_churn_last.val, g_churn_last.len);
}

void test_host_flash_pf_replacing_a_value_is_old_or_new(void) {
  host_mmio_reset();
  sim_boot();
  put(&A); put(&B); put(&C); put(&X_OLD);
  snap_take();
  const kv_t un[] = {A, B, C};
  g_fail = 0;
  unsigned n = sweep("replace", op_replace_x, un, 3, &X_OLD, &X_NEW);
  TEST_ASSERT_TRUE(n > 20u);
  TEST_ASSERT_EQUAL_UINT32(0u, g_fail);
}

void test_host_flash_pf_replacing_an_odd_sized_value_is_old_or_new(void) {
  host_mmio_reset();
  sim_boot();
  put(&A); put(&B); put(&C); put(&X5_OLD);
  snap_take();
  const kv_t un[] = {A, B, C};
  g_fail = 0;
  (void)sweep("replace-odd", op_replace_x5, un, 3, &X5_OLD, &X5_NEW);
  TEST_ASSERT_EQUAL_UINT32(0u, g_fail);
}

void test_host_flash_pf_saving_a_new_key_is_absent_or_present(void) {
  host_mmio_reset();
  sim_boot();
  put(&A); put(&B); put(&C);
  snap_take();
  const kv_t un[] = {A, B, C};
  g_fail = 0;
  /* A key that did not exist may or may not after a cut; what it may not be is
   * corrupt, and nothing else may change. check_after takes "old" as absent here. */
  uint32_t total;
  snap_restore();
  sim_boot();
  op_save_fresh();
  total = sim.step;
  for (uint32_t cut = 1; cut <= total; cut++)
    for (int mode = CUT_NONE; mode < CUT_MODES; mode++) {
      snap_restore();
      sim.illegal = 0;
      sim_arm(cut, mode);
      op_save_fresh();
      sim_boot();
      check_after("fresh", cut, mode, un, 3, NULL, NULL);
      int r = reads_as(&X_NEW);
      if (r == 2 || r == 3)
        fail("fresh", cut, mode, "new key corrupt or wrong", r);
      check_usable("fresh", cut, mode);
    }
  TEST_ASSERT_EQUAL_UINT32(0u, g_fail);
}

void test_host_flash_pf_deleting_is_present_or_absent(void) {
  host_mmio_reset();
  sim_boot();
  put(&A); put(&B); put(&C);
  snap_take();
  const kv_t un[] = {A, C};
  g_fail = 0;
  uint32_t total;
  snap_restore();
  sim_boot();
  op_delete_b();
  total = sim.step;
  for (uint32_t cut = 1; cut <= total; cut++)
    for (int mode = CUT_NONE; mode < CUT_MODES; mode++) {
      snap_restore();
      sim.illegal = 0;
      sim_arm(cut, mode);
      op_delete_b();
      sim_boot();
      check_after("delete", cut, mode, un, 2, NULL, NULL);
      int r = reads_as(&B);
      if (r == 2 || r == 3)
        fail("delete", cut, mode, "deleted key corrupt or wrong", r);
      check_usable("delete", cut, mode);
    }
  TEST_ASSERT_EQUAL_UINT32(0u, g_fail);
}

/* Fill the sector until the next save would compact, and leave the state just
 * before that save, which is then the operation under test. */
static void fill_to_the_edge(void) {
  host_mmio_reset();
  sim_boot();
  put(&A); put(&B); put(&C); put(&X_OLD);
  g_churn_last = CHURN;
  for (unsigned i = 0; i < 100000u; i++) {
    g_churn_last = CHURN;
    g_churn_last.val[0] = (uint8_t)i;
    g_churn_last.val[1] = (uint8_t)(i >> 8);
    snap_take();
    uint32_t before = sim.erases;
    TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK,
                             (uint32_t)hal_flash_save(g_churn_last.key,
                                                      g_churn_last.val,
                                                      g_churn_last.len));
    if (sim.erases != before) { /* that one compacted: stop one save earlier */
      snap_restore();
      return;
    }
  }
  TEST_ASSERT_TRUE(0); /* never filled up */
}

void test_host_flash_pf_compaction_loses_nothing_at_any_cut(void) {
  fill_to_the_edge();
  /* The key being saved, CHURN, holds its previous value (last save before the
   * edge) or the new one; everything else must be intact. */
  kv_t prev = g_churn_last;
  uint32_t i = (uint32_t)g_churn_last.val[0] | ((uint32_t)g_churn_last.val[1] << 8);
  prev.val[0] = (uint8_t)(i - 1u);
  prev.val[1] = (uint8_t)((i - 1u) >> 8);
  const kv_t un[] = {A, B, C, X_OLD};
  g_fail = 0;
  unsigned n = sweep("compaction", op_churn, un, 4, &prev, &g_churn_last);
  TEST_ASSERT_TRUE(n > 100u);
  TEST_ASSERT_EQUAL_UINT32(0u, g_fail);
}

void test_host_flash_pf_a_second_cut_inside_recovery_loses_nothing(void) {
  fill_to_the_edge();
  kv_t prev = g_churn_last;
  uint32_t i = (uint32_t)g_churn_last.val[0] | ((uint32_t)g_churn_last.val[1] << 8);
  prev.val[0] = (uint8_t)(i - 1u);
  prev.val[1] = (uint8_t)((i - 1u) >> 8);
  const kv_t un[] = {A, B, C, X_OLD};
  g_fail = 0;

  snap_restore();
  sim_boot();
  op_churn();
  uint32_t total = sim.step;
  static uint8_t mid_p[0x40000], mid_s[0x40000];
  for (uint32_t cut = 1; cut <= total; cut++) {
    /* the first cut, at primitive `cut`; remember the flash it leaves */
    snap_restore();
    sim_arm(cut, CUT_NONE);
    op_churn();
    memcpy(mid_p, (void *)(uintptr_t)FLASH_PRIMARY_STORAGE_START, PSZ);
    memcpy(mid_s, (void *)(uintptr_t)FLASH_SECONDARY_STORAGE_START, SSZ);
    /* how many primitives does the recovery after it take? */
    sim_boot();
    (void)hal_flash_read(A.key, (uint8_t[8]){0}, &(uint8_t){0});
    uint32_t rec_steps = sim.step;
    for (uint32_t cut2 = 1; cut2 <= rec_steps; cut2++)
      for (int mode = CUT_NONE; mode < CUT_MODES; mode++) {
        memcpy((void *)(uintptr_t)FLASH_PRIMARY_STORAGE_START, mid_p, PSZ);
        memcpy((void *)(uintptr_t)FLASH_SECONDARY_STORAGE_START, mid_s, SSZ);
        sim.illegal = 0;
        sim_arm(cut2, mode);
        (void)hal_flash_read(A.key, (uint8_t[8]){0}, &(uint8_t){0}); /* recovery */
        sim_boot();
        check_after("nested", cut * 1000u + cut2, mode, un, 4, &prev, &g_churn_last);
        check_usable("nested", cut * 1000u + cut2, mode);
      }
  }
  TEST_ASSERT_EQUAL_UINT32(0u, g_fail);
}

/* ---- Format compatibility ----------------------------------------------- */

/* Flash written by the old code reads back with the new: records laid out the old
 * way, one of them superseded by a deleted copy. */
/* A copy over 64 KiB: 255 keys of 255 bytes is 66.8 KB live. The seal's length must
 * survive a power cut right after the primary is erased, when the copy is the only
 * place the data is. A 16-bit byte count truncates here and the copy is dropped. */
static void big_value(uint8_t key, uint8_t gen, uint8_t *v) {
  for (unsigned i = 0; i < 255u; i++)
    v[i] = (uint8_t)(key * 7u + i * 3u + gen);
}

void test_host_flash_pf_a_copy_over_64k_survives_a_cut_after_the_erase(void) {
  host_mmio_reset();
  sim_boot();
  uint8_t v[255];
  for (unsigned k = 0; k < 255u; k++) {
    big_value((uint8_t)k, 0, v);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK, (uint32_t)hal_flash_save((uint8_t)k, v, 255));
  }
  /* Replace keys until the next save compacts; keep a snapshot just before it. */
  unsigned k = 0;
  uint8_t gen = 1;
  for (;; k++) {
    if (k == 255u) { k = 0; gen++; }
    snap_take();
    uint32_t e0 = sim.erases;
    big_value((uint8_t)k, gen, v);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK, (uint32_t)hal_flash_save((uint8_t)k, v, 255));
    if (sim.erases != e0)
      break;
    TEST_ASSERT_TRUE(gen < 4u);
  }
  /* Dry run of that save to learn where its primary erase falls. */
  snap_restore();
  sim_boot();
  big_value((uint8_t)k, gen, v);
  (void)hal_flash_save((uint8_t)k, v, 255);
  TEST_ASSERT_TRUE(sim.n_erase >= 2u);
  uint32_t cut = sim.erase_step[1] + 1u; /* the first copy-back program */
  snap_restore();
  sim_arm(cut, CUT_NONE);
  (void)hal_flash_save((uint8_t)k, v, 255);
  sim_boot();
  unsigned lost = 0;
  for (unsigned q = 0; q < 255u; q++) {
    uint8_t out[255], sz = 0;
    uint8_t want[255];
    big_value((uint8_t)q, (uint8_t)(q == k ? gen : (q < k ? gen : (uint8_t)(gen - 1u))), want);
    if (hal_flash_read((uint8_t)q, out, &sz) != HAL_OK || sz != 255u ||
        (memcmp(out, want, 255) != 0 && q != k))
      lost++;
  }
  TEST_ASSERT_EQUAL_UINT32(0u, lost);
}

void test_host_flash_pf_flash_written_by_the_old_code_still_reads(void) {
  host_mmio_reset();
  sim_boot();
  uint8_t *p = (uint8_t *)(uintptr_t)FLASH_PRIMARY_STORAGE_START;
  /* deleted record of key 0x55, then a valid one, then key 0x56 */
  const uint8_t img[] = {
      0x1A, 0x55, 2, 0x00, 0x77, 0x99, 0x99, 0x99, /* deleted, reserved garbage */
      0x1A, 0x55, 2, 0x01, 0x12, 0x30 ^ 0x31, 0x30, 0x31, /* valid, crc = xor */
      0x1A, 0x56, 4, 0x01, 0x00, 0x01 ^ 2 ^ 3 ^ 4, 1, 2, 3, 4};
  memcpy(p, img, sizeof img);
  const kv_t k55 = {0x55, 2, {0x30, 0x31}};
  const kv_t k56 = {0x56, 4, {1, 2, 3, 4}};
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)reads_as(&k55));
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)reads_as(&k56));
  const kv_t k55b = {0x55, 2, {0x40, 0x41}};
  put(&k55b);
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)reads_as(&k55b));
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)reads_as(&k56));
}

/* The contract a caller can rely on to tell an absent key from a damaged one. */
void test_host_flash_pf_absent_and_corrupt_are_distinguishable(void) {
  host_mmio_reset();
  sim_boot();
  uint8_t buf[8] = {0};
  uint8_t sz = 99;
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_ERR,
                           (uint32_t)hal_flash_read(0x61, buf, &sz));
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)sz); /* absent: size 0 */
  const kv_t k = {0x62, 4, {1, 2, 3, 4}};
  put(&k);
  /* damage the stored value: clearing a bit is a legal flash write */
  uint8_t *p = (uint8_t *)(uintptr_t)FLASH_PRIMARY_STORAGE_START;
  p[6] &= 0xFE;
  sz = 0;
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_ERR,
                           (uint32_t)hal_flash_read(0x62, buf, &sz));
  TEST_ASSERT_EQUAL_UINT32(4u, (uint32_t)sz); /* corrupt: size > 0 */
}

/* ---- hal_boot_rollback_floor: the read-only view of key 0x21 ------------- */

void test_host_boot_floor_absent_reads_as_zero(void) {
  host_mmio_reset();
  sim_boot();
  uint32_t f = 0xDEADBEEFu;
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK, (uint32_t)hal_boot_rollback_floor(&f));
  TEST_ASSERT_EQUAL_UINT32(0u, f);
}

void test_host_boot_floor_reads_what_stage2_wrote(void) {
  host_mmio_reset();
  sim_boot();
  const uint8_t v[4] = {0x78, 0x56, 0x34, 0x12}; /* little-endian, as stage-2 writes */
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK,
                           (uint32_t)hal_flash_save(HAL_BOOT_KV_KEY_ROLLBACK_FLOOR, v, 4));
  uint32_t f = 0;
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK, (uint32_t)hal_boot_rollback_floor(&f));
  TEST_ASSERT_EQUAL_UINT32(0x12345678u, f);
}

void test_host_boot_floor_wrong_length_or_bad_crc_is_an_error_and_zero(void) {
  host_mmio_reset();
  sim_boot();
  const uint8_t three[3] = {1, 2, 3};
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK,
                           (uint32_t)hal_flash_save(HAL_BOOT_KV_KEY_ROLLBACK_FLOOR, three, 3));
  uint32_t f = 7;
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_ERR_IO, (uint32_t)hal_boot_rollback_floor(&f));
  TEST_ASSERT_EQUAL_UINT32(0u, f);

  /* A record of the right length whose value no longer matches its CRC. */
  host_mmio_reset();
  const uint8_t four[4] = {0x01, 0x00, 0x00, 0x00};
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK,
                           (uint32_t)hal_flash_save(HAL_BOOT_KV_KEY_ROLLBACK_FLOOR, four, 4));
  uint8_t *rec = (uint8_t *)(uintptr_t)FLASH_PRIMARY_STORAGE_START;
  rec[6] = 0x00; /* clear a set bit of the first value byte: programming only clears */
  f = 7;
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_ERR_IO, (uint32_t)hal_boot_rollback_floor(&f));
  TEST_ASSERT_EQUAL_UINT32(0u, f);
}

/* A value longer than a floor, stored at the floor's key (the store does not stop
 * it): hal_flash_read copies all of it, so the accessor's buffer has to hold the
 * longest value. Run under ASan, an undersized buffer is a stack-buffer-overflow. */
void test_host_boot_floor_a_200_byte_value_is_an_error_not_an_overflow(void) {
  host_mmio_reset();
  sim_boot();
  uint8_t big[200];
  for (unsigned i = 0; i < sizeof big; i++)
    big[i] = (uint8_t)(0xA0u + i);
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_OK,
                           (uint32_t)hal_flash_save(HAL_BOOT_KV_KEY_ROLLBACK_FLOOR, big, 200));
  uint32_t f = 7;
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_ERR_IO, (uint32_t)hal_boot_rollback_floor(&f));
  TEST_ASSERT_EQUAL_UINT32(0u, f);
}

void test_host_boot_floor_null_is_rejected(void) {
  TEST_ASSERT_EQUAL_UINT32((uint32_t)HAL_ERR_INVALID_ARG,
                           (uint32_t)hal_boot_rollback_floor(NULL));
}

NAVTEST_CASE_DECL(test_host_boot_floor_absent_reads_as_zero);
NAVTEST_CASE_DECL(test_host_boot_floor_reads_what_stage2_wrote);
NAVTEST_CASE_DECL(test_host_boot_floor_wrong_length_or_bad_crc_is_an_error_and_zero);
NAVTEST_CASE_DECL(test_host_boot_floor_a_200_byte_value_is_an_error_not_an_overflow);
NAVTEST_CASE_DECL(test_host_boot_floor_null_is_rejected);
NAVTEST_CASE_DECL(test_host_flash_pf_replacing_a_value_is_old_or_new);
NAVTEST_CASE_DECL(test_host_flash_pf_replacing_an_odd_sized_value_is_old_or_new);
NAVTEST_CASE_DECL(test_host_flash_pf_saving_a_new_key_is_absent_or_present);
NAVTEST_CASE_DECL(test_host_flash_pf_deleting_is_present_or_absent);
NAVTEST_CASE_DECL(test_host_flash_pf_compaction_loses_nothing_at_any_cut);
NAVTEST_CASE_DECL(test_host_flash_pf_a_second_cut_inside_recovery_loses_nothing);
NAVTEST_CASE_DECL(test_host_flash_pf_a_copy_over_64k_survives_a_cut_after_the_erase);
NAVTEST_CASE_DECL(test_host_flash_pf_flash_written_by_the_old_code_still_reads);
NAVTEST_CASE_DECL(test_host_flash_pf_absent_and_corrupt_are_distinguishable);

static const navtest_case_t flash_pf_cases[] = {
    NAVTEST_CASE(test_host_boot_floor_absent_reads_as_zero),
    NAVTEST_CASE(test_host_boot_floor_reads_what_stage2_wrote),
    NAVTEST_CASE(test_host_boot_floor_wrong_length_or_bad_crc_is_an_error_and_zero),
    NAVTEST_CASE(test_host_boot_floor_a_200_byte_value_is_an_error_not_an_overflow),
    NAVTEST_CASE(test_host_boot_floor_null_is_rejected),
    NAVTEST_CASE(test_host_flash_pf_replacing_a_value_is_old_or_new),
    NAVTEST_CASE(test_host_flash_pf_replacing_an_odd_sized_value_is_old_or_new),
    NAVTEST_CASE(test_host_flash_pf_saving_a_new_key_is_absent_or_present),
    NAVTEST_CASE(test_host_flash_pf_deleting_is_present_or_absent),
    NAVTEST_CASE(test_host_flash_pf_compaction_loses_nothing_at_any_cut),
    NAVTEST_CASE(test_host_flash_pf_a_second_cut_inside_recovery_loses_nothing),
    NAVTEST_CASE(test_host_flash_pf_a_copy_over_64k_survives_a_cut_after_the_erase),
    NAVTEST_CASE(test_host_flash_pf_flash_written_by_the_old_code_still_reads),
    NAVTEST_CASE(test_host_flash_pf_absent_and_corrupt_are_distinguishable),
};

const navtest_suite_t test_flash_powerfail_suite = {
    .name = "FLASH POWER-FAIL (host)",
    .cases = flash_pf_cases,
    .count = sizeof(flash_pf_cases) / sizeof(flash_pf_cases[0]),
    .between = NULL,
};
