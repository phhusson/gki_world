# Userspace build for the standalone QSEECom GPFS/RPMB supplicant.
# This is separate from the kernel-module Makefile (qseecom.ko).

CROSS_COMPILE ?= aarch64-linux-gnu-
CC := $(CROSS_COMPILE)gcc
CFLAGS ?= -O2 -g -Wall -Wextra

qcom-supplicant: qcom_supplicant.c
	$(CC) $(CFLAGS) -pthread $< -o $@
