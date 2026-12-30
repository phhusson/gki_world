# SPDX-License-Identifier: GPL-2.0-only
SRCDIR := $(src)
include $(SRCDIR)/Make.config

FIXED_CPPFLAGS := -D__STN_8500=30 -DLINUX -D__ARM_LINUX -UCONFIG_DEBUG_FS
ccflags-y := -I$(SRCDIR) $(FIXED_CPPFLAGS) -Wno-unused-variable -Wno-unused-function -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast -Wno-misleading-indentation -Wno-format -Wno-missing-prototypes -Wno-missing-declarations

GENERIC_CM_FILES := $(shell cd $(SRCDIR); find cm -name "*.c")
GENERIC_CM_FILES := $(filter-out $(CMENGINESRC_COPY_NO_BUILD), $(GENERIC_CM_FILES))

CM_OBJS := $(GENERIC_CM_FILES:.c=.o)
CM_OBJS += cmld.o cm_syscall.o osal-kernel.o cm_service.o configuration.o cm_dma.o cm_kapi.o

obj-m := u8500_cm.o
u8500_cm-y := $(CM_OBJS)
