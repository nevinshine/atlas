CC = gcc
CFLAGS = -m32 -Wall -Wextra -g -I../../runtime/libc/include -I../../runtime/libatlas/include -ffreestanding -nostdinc -fno-builtin -fPIE -fno-stack-protector -MMD -MP
LDFLAGS = -nostartfiles -nodefaultlibs -pie -Wl,--dynamic-linker=/lib/aether

CRT0_O = ../../runtime/crt/crt0.o
SYSCALL_O = ../../runtime/crt/syscall.o
LIBC_A = ../../runtime/libc/libc.a
LIBATLAS_A = ../../runtime/libatlas/libatlas.a
LIBS = $(CRT0_O) $(SYSCALL_O) -Wl,--start-group $(LIBC_A) $(LIBATLAS_A) -Wl,--end-group

APPS = init cat echo wc test memtest memfault tlstest threadtest pthreadtest pipetest fdtest pipetest2 blocktest socktest
DEPS = $(addsuffix .d,$(APPS))

all: $(APPS)

-include $(DEPS)

$(APPS): %: %.c $(LIBC_A) $(LIBATLAS_A) $(CRT0_O) $(SYSCALL_O)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS) $(LIBS)

clean:
	rm -f $(APPS) $(DEPS)

.PHONY: all clean
