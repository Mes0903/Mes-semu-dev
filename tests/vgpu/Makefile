# Native Linux checks. No kernel, guest filesystem or emulator build needed.
HOSTCC ?= cc
HOST_OUT ?= build
TIMEOUT := timeout -k 2s 15s
ROOT := ../..
HEADERS := $(wildcard $(ROOT)/*.h) Makefile
FLAGS := -std=gnu11 -Wall -Wextra -Werror -I$(ROOT) -include common.h \
         -DSEMU_FEATURE_VIRTIONET=0 -DSEMU_FEATURE_VIRTIOSND=0
SDL = $(shell pkg-config --cflags --libs sdl2)
GL = $(shell pkg-config --cflags --libs sdl2 epoxy 'virglrenderer >= 1.2.0') -pthread
VIRGL := -DSEMU_FEATURE_VIRGL=1 -DSEMU_FEATURE_VIRTIOGPU=1
GPU := $(addprefix $(ROOT)/,virtio-gpu.c virtio-gpu-sw.c virtio-gpu-virgl.c \
       virtio-gpu-chain.c vgpu-renderer.c vgpu-renderer-inputs.c vgpu-executor.c \
       vgpu-display-bridge.c vgpu-gl.c vgpu-image-gl.c vgpu-presenter-gl.c)
WINDOW := $(ROOT)/window-sdl.c
INPUT := $(ROOT)/virtio-input-event.c
SW := test-input test-sw test-sw-input
TESTS := $(SW) test-window-gl test-virgl

.PHONY: check clean
check: $(addprefix $(HOST_OUT)/,$(TESTS))
	@set -e; for test in $(SW); do \
	    SDL_VIDEODRIVER=dummy SDL_RENDER_DRIVER=software $(TIMEOUT) $(HOST_OUT)/$$test; \
	done
	@set -e; export SDL_VIDEODRIVER=offscreen LIBGL_ALWAYS_SOFTWARE=1; \
	for mode in abort inactive headless close; do \
	    $(TIMEOUT) $(HOST_OUT)/test-window-gl $$mode; \
	done; \
	$(TIMEOUT) $(HOST_OUT)/test-virgl

$(HOST_OUT):
	mkdir -p $@

$(HOST_OUT)/test-input: FLAGS += -DSEMU_FEATURE_VIRTIOGPU=0
$(HOST_OUT)/test-input $(HOST_OUT)/test-sw-input: FLAGS += -DSEMU_FEATURE_VIRTIOINPUT=1 \
    -Wl,--wrap=SDL_GetPerformanceCounter,--wrap=SDL_GetPerformanceFrequency,--wrap=SDL_SetRelativeMouseMode
$(HOST_OUT)/test-input $(HOST_OUT)/test-sw-input: $(INPUT)
$(HOST_OUT)/test-sw: FLAGS += -DSEMU_FEATURE_VIRTIOINPUT=0
$(HOST_OUT)/test-sw $(HOST_OUT)/test-sw-input: FLAGS += -DSEMU_FEATURE_VIRTIOGPU=1 -Wl,--wrap=SDL_RenderPresent
$(HOST_OUT)/test-sw $(HOST_OUT)/test-sw-input: $(ROOT)/vgpu-display-bridge.c
$(addprefix $(HOST_OUT)/,$(SW)): test-window-sw.c $(WINDOW) $(ROOT)/window-sw.c $(HEADERS) | $(HOST_OUT)
	$(HOSTCC) $(HOSTCFLAGS) $(FLAGS) -DSEMU_FEATURE_VIRGL=0 $(filter %.c,$^) $(SDL) -o $@

$(HOST_OUT)/test-window-gl: test-window-gl.c $(WINDOW) $(ROOT)/window-gl.c $(INPUT) $(GPU) $(HEADERS) | $(HOST_OUT)
	$(HOSTCC) $(HOSTCFLAGS) $(FLAGS) $(VIRGL) -DSEMU_FEATURE_VIRTIOINPUT=1 \
	    $(filter %.c,$^) $(GL) -o $@

$(HOST_OUT)/test-virgl: test-virgl.c $(GPU) $(HEADERS) | $(HOST_OUT)
	$(HOSTCC) $(HOSTCFLAGS) $(FLAGS) $(VIRGL) -DSEMU_FEATURE_VIRTIOINPUT=0 \
	    $(filter %.c,$^) -Wl,--wrap=SDL_GL_SwapWindow $(GL) -o $@

clean:
	$(RM) $(addprefix $(HOST_OUT)/,$(TESTS))
