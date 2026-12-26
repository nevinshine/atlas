# Atlas libc test Makefile
# Explicitly separates:
#   - host-tests:        native host-linked smoke tests (DO NOT validate Atlas i386 libc.a;
#                        excludes Atlas-internal tests such as env/test_env)
#   - atlas-i386-tests:  freestanding ELF32 builds linked against Atlas libc.a + libatlas.a + crt
#                        (building ELF32 binaries does NOT prove runtime execution under Atlas)

.DEFAULT_GOAL := all

HOST_CC ?= gcc
HOST_CFLAGS = -Wall -Wextra -g -fno-builtin -MMD -MP

ATLAS_CC ?= gcc
ATLAS_CFLAGS = -m32 -Wall -Wextra -g -ffreestanding -fno-builtin -fPIE -fno-stack-protector \
               -I../include -I../../libatlas/include -I../../../include -I../../ -MMD -MP
ATLAS_LDFLAGS = -nostartfiles -nodefaultlibs -pie -Wl,--dynamic-linker=/lib/aether

CRT0_O = ../../crt/crt0.o
SYSCALL_O = ../../crt/syscall.o
LIBC_A = ../libc.a
LIBATLAS_A = ../../libatlas/libatlas.a
ATLAS_LIBS = $(CRT0_O) $(SYSCALL_O) -Wl,--start-group $(LIBC_A) $(LIBATLAS_A) -Wl,--end-group

# Portable smoke tests compiled against the host toolchain / host libc.
HOST_TEST_NAMES = memory/test_memcpy memory/test_memmove memory/test_memset memory/test_memcmp \
                  memory/test_memchr string/test_string ctype/test_ctype stdlib/test_stdlib \
                  malloc/test_malloc stdio/test_stdio format/test_format

# Atlas ELF32 tests compiled against Atlas headers, CRT, libc.a, and libatlas.a.
# Includes env/test_env, which calls Atlas-internal __env_init(atlas_boot_info_t *).
ATLAS_TEST_NAMES = $(HOST_TEST_NAMES) env/test_env

HOST_OUT = build/host
ATLAS_OUT = build/atlas-i386

HOST_BINS = $(addprefix $(HOST_OUT)/,$(HOST_TEST_NAMES))
ATLAS_BINS = $(addprefix $(ATLAS_OUT)/,$(ATLAS_TEST_NAMES))
HOST_DEPS = $(addsuffix .d,$(HOST_BINS))
ATLAS_DEPS = $(addsuffix .d,$(ATLAS_BINS))

.PHONY: all host-tests run-host-tests atlas-i386-tests check-atlas-deps clean

all: host-tests

-include $(HOST_DEPS) $(ATLAS_DEPS)

# --- Host-side smoke tests (native host libc, NOT Atlas libc.a) ---
host-tests: $(HOST_BINS)

$(HOST_OUT)/%: %.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) $< -o $@

run-host-tests: host-tests
	@echo "=== Running host smoke tests (arch: $$(uname -m), host libc — NOT Atlas libc.a) ==="
	@WORKDIR="$$(mktemp -d)"; \
	trap 'rm -rf "$$WORKDIR"' EXIT; \
	passed=0; \
	for test in $(HOST_BINS); do \
		echo "Running $$test (host)..."; \
		(cd "$$WORKDIR" && "$(CURDIR)/$$test") || exit 1; \
		passed=$$((passed + 1)); \
	done; \
	echo "PASS: $$passed/$(words $(HOST_BINS)) host smoke tests (does not validate Atlas 32-bit libc.a)"

# --- Atlas i386 freestanding ELF32 tests (linked against Atlas libc.a) ---
check-atlas-deps:
	@if ! echo 'int x;' | $(ATLAS_CC) -m32 -ffreestanding -c -x c - -o /dev/null 2>/dev/null; then \
		echo "MISSING: 32-bit freestanding compiler support ($(ATLAS_CC) -m32)" >&2; \
		exit 1; \
	fi
	@echo "OK: $(ATLAS_CC) -m32 freestanding support available"

atlas-i386-tests: check-atlas-deps $(ATLAS_BINS)
	@echo "Built $(words $(ATLAS_BINS))/$(words $(ATLAS_BINS)) Atlas ELF32 test binaries under $(ATLAS_OUT)/"
	@echo "NOTE: Build success verifies compilation/linking against Atlas libc.a only; it does NOT verify runtime execution under Atlas."

$(ATLAS_OUT)/%: %.c $(LIBC_A) $(LIBATLAS_A) $(CRT0_O) $(SYSCALL_O)
	@mkdir -p $(dir $@)
	$(ATLAS_CC) $(ATLAS_CFLAGS) $< -o $@ $(ATLAS_LDFLAGS) $(ATLAS_LIBS)

clean:
	rm -rf $(HOST_OUT) $(ATLAS_OUT)
