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
 * @file test_usb_cdc_str.c
 * @brief The product-string copy refuses whole: a name that does not fit leaves
 *        the old one exactly as it was.
 */
#include "test_usb_cdc_str.h"

#include "internal/usb_cdc_str.h"
#include "navtest/navtest.h"

#include <string.h>

#define CAP 30u

NAVTEST_CASE_DECL(test_usb_str_copies_a_name_that_fits);
NAVTEST_CASE_DECL(test_usb_str_accepts_exactly_the_cap);
NAVTEST_CASE_DECL(test_usb_str_refuses_one_over_the_cap_and_changes_nothing);
NAVTEST_CASE_DECL(test_usb_str_refuses_null_and_empty_and_changes_nothing);

void test_usb_str_copies_a_name_that_fits(void) {
  char dst[CAP + 1u] = "NavHAL USB CDC";
  TEST_ASSERT_TRUE(usb_cdc_str_set(dst, CAP, "NavHAL Loader 2"));
  TEST_ASSERT_TRUE(strcmp(dst, "NavHAL Loader 2") == 0);
}

void test_usb_str_accepts_exactly_the_cap(void) {
  char dst[CAP + 1u] = "old";
  const char *thirty = "123456789012345678901234567890";
  TEST_ASSERT_TRUE(strlen(thirty) == CAP);
  TEST_ASSERT_TRUE(usb_cdc_str_set(dst, CAP, thirty));
  TEST_ASSERT_TRUE(strcmp(dst, thirty) == 0);
}

void test_usb_str_refuses_one_over_the_cap_and_changes_nothing(void) {
  char dst[CAP + 1u] = "NavHAL USB CDC";
  const char *thirty_one = "1234567890123456789012345678901";
  TEST_ASSERT_TRUE(!usb_cdc_str_set(dst, CAP, thirty_one));
  /* The old value survives whole: not truncated, not half-overwritten. */
  TEST_ASSERT_TRUE(strcmp(dst, "NavHAL USB CDC") == 0);
}

void test_usb_str_refuses_null_and_empty_and_changes_nothing(void) {
  char dst[CAP + 1u] = "NavHAL USB CDC";
  TEST_ASSERT_TRUE(!usb_cdc_str_set(dst, CAP, NULL));
  TEST_ASSERT_TRUE(!usb_cdc_str_set(dst, CAP, ""));
  TEST_ASSERT_TRUE(strcmp(dst, "NavHAL USB CDC") == 0);
}

static const navtest_case_t usb_str_cases[] = {
    NAVTEST_CASE(test_usb_str_copies_a_name_that_fits),
    NAVTEST_CASE(test_usb_str_accepts_exactly_the_cap),
    NAVTEST_CASE(test_usb_str_refuses_one_over_the_cap_and_changes_nothing),
    NAVTEST_CASE(test_usb_str_refuses_null_and_empty_and_changes_nothing),
};

const navtest_suite_t test_usb_cdc_str_suite = {
    .name = "USB CDC STRING (host)",
    .cases = usb_str_cases,
    .count = sizeof(usb_str_cases) / sizeof(usb_str_cases[0]),
    .between = NULL,
};
