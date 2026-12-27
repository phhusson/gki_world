# SPDX-License-Identifier: GPL-2.0
ccflags-y += -I$(srctree)/drivers/tee/teegris
ccflags-y += -I$(srctree)/drivers/tee/teegris/include
ccflags-$(CONFIG_TZDEV_DEPLOY_TZAR) += -D"_STR(s)=\#s" -D"KBUILD_SRC=_STR($(KBUILD_SRC))"
ccflags-$(CONFIG_SOC_EXYNOS9820) += -DTZDEV_BOOST_CLUSTER_2

obj-$(CONFIG_TEEGRIS) += teegris.o

teegris-y := core.o
teegris-y += sysdep.o
teegris-y += tz_cdev.o
teegris-y += tz_cred.o
teegris-y += tz_iwio.o
teegris-y += tz_iwservice.o
teegris-y += tz_iwsock.o
teegris-y += tz_mem.o
teegris-y += tz_platform.o
teegris-y += tz_ree_time.o
teegris-y += tz_uiwsock.o
teegris-y += tzdev.o
teegris-y += umem.o

teegris-y += lib/circ_buf.o
teegris-y += lib/circ_buf_packet.o

teegris-$(CONFIG_TZDEV_KTHREADS_SMPBOOT) += tz_kthread_pool_smpboot.o
teegris-$(CONFIG_TZDEV_DEPLOY_TZAR)      += tz_deploy_tzar.o
teegris-$(CONFIG_TZIRS)                  += tzirs.o
teegris-$(CONFIG_TZLOG)                  += tz_iwlog.o
teegris-$(CONFIG_TZ_BOOT_LOG)            += tz_iw_boot_log.o
