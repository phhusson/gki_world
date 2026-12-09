# SPDX-License-Identifier: GPL-2.0-only

obj-m += s5k3j1.o

# The kernel uses per-task stack protection; OOT modules built without the
# matching canary flags would reference the unexported __stack_chk_guard.
CFLAGS_s5k3j1.o := -fno-stack-protector
