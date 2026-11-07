# SPDX-License-Identifier: GPL-2.0

TEST_PROGS := run_fat_tests.sh
TEST_GEN_PROGS_EXTENDED := rename_exchange
TEST_GEN_PROGS := shrink shrink_fault
LOCAL_HDRS := fault_nbd.h ../freeze/loop_util.h
CFLAGS += -O2 -g -Wall $(KHDR_INCLUDES)

include ../../lib.mk
