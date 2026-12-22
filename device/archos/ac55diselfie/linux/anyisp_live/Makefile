CC       ?= aarch64-linux-gnu-gcc
GLSLANG  ?= glslangValidator
VK_INC   ?=
CFLAGS   ?= -O2 -Wall -Wno-unused-function -I. $(if $(VK_INC),-I$(VK_INC),-I.vk_inc)
LDFLAGS  ?= -lm -ldl

SRCS = ac55_anyisp_live.c anyisp_profile.c fast_awb.c
SPVS = raw_isp_fs.vert.spv raw_isp_fs.frag.spv

all: ac55_anyisp_live $(SPVS)

.vk_inc:
	mkdir -p $@
	ln -s /usr/include/vulkan $@/vulkan
	ln -s /usr/include/vk_platform.h $@/vk_platform.h 2>/dev/null || true
	ln -s /usr/include/vk_video $@/vk_video 2>/dev/null || true

ac55_anyisp_live: $(SRCS) vk_dyn.h anyisp_profile.h fast_awb.h $(if $(VK_INC),,.vk_inc)
	$(CC) $(CFLAGS) $(SRCS) -o $@ $(LDFLAGS)

%.spv: %
	$(GLSLANG) -V $< -o $@

clean:
	rm -rf ac55_anyisp_live $(SPVS) .vk_inc

.PHONY: all clean
