SUNSTONE_CACHE ?= $(HOME)/.cache/sunstoneos
BUILD ?= $(SUNSTONE_CACHE)/build/npu-toolkit
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -Werror -MMD -MP
CPPFLAGS += -DNBG_MODEL_OFFLINE -I../../include -I../../apps/os
vpath %.c ../../drivers/npu ../../drivers/storage ../../apps/os
core := $(addprefix $(BUILD)/,npucc.o encoder.o sp.o conv.o subsample2.o activation.o linear.o transpose.o matmul.o deep.o softmax.o layernorm.o glu.o slice.o heads.o attn_dot.o attn_reduce.o attn_rescale.o attn_finish.o shader.o gather.o relative.o resize.o requantize.o division.o pad.o depthwise.o subsample_eval.o subsample_layout.o silu.o emulate.o legacy.o storage_digest.o)
loader := $(addprefix $(BUILD)/,nbg_model.o nbg_assembly.o nbg_relocation.o nbg_checksum.o npu-graph-index.o)
objects := $(core) $(loader) $(BUILD)/sh_eval.o $(BUILD)/mean_binary.o $(BUILD)/main.o

$(BUILD)/npucc: $(objects)
	$(CC) $(LDFLAGS) -o $@ $^ -lm

.PHONY: lib
lib: $(BUILD)/libnpucc.a

$(BUILD)/libnpucc.a: $(core) $(BUILD)/nbg_model.o
	$(AR) rcs $@ $^

$(BUILD)/%.o: %.c Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

-include $(objects:.o=.d)

.PHONY: check-sh
check-sh: $(BUILD)/check-sh
	$<

$(BUILD)/check-sh: ../../checks/npu-sh-eval.c $(addprefix $(BUILD)/,shader.o requantize.o sh_eval.o)
	$(CC) $(CPPFLAGS) -I. $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) -lm

-include $(BUILD)/check-sh.d
