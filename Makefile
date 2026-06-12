# SPSC bench Makefile
# 默认 release，arch=native；上测试机时 make arch=skylake-avx512

NAME    := spsc_bench
SRCDIR  := src
BLDDIR  := build
BINDIR  := bin

SRCS    := $(SRCDIR)/bench.cpp
OBJS    := $(BLDDIR)/bench.o
DEPS    := $(OBJS:.o=.d)

CXX     ?= g++
arch    ?= native
debug   ?= 0

# 公用 flags
CXXFLAGS_COMMON := \
	-std=c++17 \
	-Wall -Wextra \
	-Wno-unused-parameter -Wno-unused-function \
	-fno-rtti -fno-exceptions \
	-MMD -MP

ifeq ($(debug),1)
CXXFLAGS := $(CXXFLAGS_COMMON) -O0 -g3
else
# -O3 + LTO 让 try_push / try_pop 内联进 main
# -march=skylake-avx512 让 152B memcpy 用 ZMM 而不是 SSE2
# -fno-plt / -fno-semantic-interposition 是顺手开
CXXFLAGS := $(CXXFLAGS_COMMON) \
	-O3 -DNDEBUG \
	-march=$(arch) -mtune=$(arch) \
	-fomit-frame-pointer \
	-fno-semantic-interposition \
	-fno-plt \
	-flto
endif

LDFLAGS := -lpthread
ifneq ($(debug),1)
LDFLAGS += -flto -fuse-linker-plugin
endif

.PHONY: all run clean asm tsan help remote

all: $(BINDIR)/$(NAME)

$(BINDIR)/$(NAME): $(OBJS) | $(BINDIR)
	@printf "  LD   %s\n" "$@"
	@$(CXX) $(CXXFLAGS) -o $@ $(OBJS) $(LDFLAGS)

$(BLDDIR)/%.o: $(SRCDIR)/%.cpp | $(BLDDIR)
	@printf "  CXX  %s\n" "$<"
	@$(CXX) $(CXXFLAGS) -c $< -o $@

-include $(DEPS)

$(BLDDIR) $(BINDIR):
	@mkdir -p $@

run: $(BINDIR)/$(NAME)
	@./$(BINDIR)/$(NAME)

# 看 try_push / try_pop 内联后的汇编
asm: $(BLDDIR)/bench.s
$(BLDDIR)/bench.s: $(SRCDIR)/bench.cpp | $(BLDDIR)
	@$(CXX) $(CXXFLAGS) -S -fverbose-asm -o $@ $<

tsan: CXXFLAGS := $(CXXFLAGS_COMMON) -O1 -g -fsanitize=thread
tsan: LDFLAGS  := -lpthread -fsanitize=thread
tsan: clean $(BINDIR)/$(NAME)

clean:
	@rm -rf $(BLDDIR) $(BINDIR)

# --- 远程测试机 (测题面机器) ---------------------------------------
HOST := 120.55.166.26
PORT := 40012
USER := yyang
RDIR := ~/spsc
# remote.py needs pexpect; the system python3 has it, a brew/venv python3 on
# PATH may not. Default to the system interpreter; override with `make remote
# PYTHON=python3` if your PATH python3 has pexpect.
PYTHON ?= /usr/bin/python3

remote:
	@$(PYTHON) scripts/remote.py run "mkdir -p $(RDIR)"
	@$(PYTHON) scripts/remote.py put src       "$(RDIR)/"
	@$(PYTHON) scripts/remote.py put Makefile  "$(RDIR)/Makefile"
	@$(PYTHON) scripts/remote.py run \
	    "source /opt/rh/devtoolset-9/enable && cd $(RDIR) && make clean && make arch=skylake-avx512"
	@$(PYTHON) scripts/remote.py run \
	    "cd $(RDIR) && taskset -c 9-17 ./bin/$(NAME)"

help:
	@echo "  make                build (arch=native, O3+LTO)"
	@echo "  make arch=skylake-avx512   build for the test box"
	@echo "  make debug=1        -O0 -g"
	@echo "  make tsan           ThreadSanitizer"
	@echo "  make asm            dump assembly"
	@echo "  make run            build + run"
	@echo "  make remote         copy + build + run on test box"
	@echo "  make clean"
