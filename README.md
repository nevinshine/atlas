<p align="center">
  <h1 align="center">Atlas</h1>
  <p align="center">
    <strong>A ground-up operating system research project exploring kernel architecture, memory management, process isolation, storage, networking, and userspace runtime design.</strong>
  </p>
  <p align="center">
    <a href="#architecture">Architecture</a> · <a href="#current-status">Status</a> · <a href="#milestones">Milestones</a> · <a href="#building">Building</a> · <a href="#testing">Testing</a>
  </p>
</p>

---

Atlas is an experimental 32-bit x86 operating system and systems research kernel focused on the engineering of core operating-system abstractions.

The project develops from the hardware and kernel foundations upward, covering protected-mode execution, physical and virtual memory, process isolation, scheduling, system calls, filesystems, synchronization, networking, and a custom userspace runtime.

Rather than treating an operating system as a single monolithic implementation, Atlas explores how independently designed subsystems can interact through explicit interfaces and well-defined ownership boundaries.

Its current implementation includes:

- A 32-bit x86 protected-mode kernel.
- Physical and virtual memory management.
- Process and thread management with timer-driven scheduling.
- Ring 3 userspace execution and ELF32 loading.
- A virtual filesystem with RAMFS, DevFS, and EXT2.
- A generic block-device abstraction and RAM disk.
- IPC pipes, synchronization primitives, and futex support.
- A layered Ethernet, ARP, IPv4, ICMP, and UDP networking stack.
- UDP socket integration with userspace.
- A freestanding userspace runtime, `libatlas`, and a partial libc implementation.

> [!NOTE]
> Atlas is an experimental operating system, not a production OS. Its subsystems have different levels of implementation and validation. The project prioritizes architectural experimentation, explicit interfaces, and incremental development over production compatibility or broad hardware support.

---

## Why Atlas?

Atlas explores operating-system engineering through implementation rather than treating kernel architecture as an abstract topic.

The project focuses on a fundamental question:

**How can an operating system be constructed from explicit, independently testable mechanisms while maintaining predictable boundaries between its subsystems?**

This approach influences the development of the kernel, filesystem, networking stack, and userspace runtime.

Instead of implementing a complete feature set at once, Atlas develops through incremental milestones. Each milestone introduces a subsystem or extends an existing interface, with kernel-level checks and userspace test programs used to investigate its behavior.

The result is a progressively evolving experimental OS in which implementation decisions, architectural constraints, and integration problems remain visible.

---

## Architecture

Atlas is designed as a layered operating system. Kernel subsystems expose interfaces to higher layers instead of requiring consumers to understand their internal implementation.

```mermaid
graph TD
    subgraph Userspace
        APP["Userspace Applications"]
        CRT["CRT / Aether Runtime"]
        LIB["libatlas / libc"]
    end

    subgraph Kernel
        SC["System Call Interface"]

        subgraph Storage
            VFS["Virtual File System"]
            FS["RAMFS · DevFS · EXT2"]
            BD["Block Device Layer"]
            ST["RAM Disk"]
        end

        subgraph Networking
            SK["Socket API"]
            UDP["UDP"]
            IP["IPv4"]
            ARP["ARP"]
            ICMP["ICMP"]
            ETH["Ethernet"]
            ND["Network Device Layer"]
            NIC["dummy0"]
        end

        subgraph Core
            PROC["Process Manager"]
            SCHED["Scheduler"]
            VMM["Virtual Memory"]
            PMM["Physical Memory"]
            SYNC["Synchronization"]
            IPC["Pipes / IPC"]
        end
    end

    APP --> CRT
    CRT --> LIB
    LIB --> SC

    SC --> VFS
    VFS --> FS
    FS --> BD
    BD --> ST

    SC --> SK
    SK --> UDP
    UDP --> IP
    IP --> ARP
    IP --> ICMP
    ARP --> ETH
    ICMP --> ETH
    ETH --> ND
    ND --> NIC

    SC --> PROC
    PROC --> VMM
    VMM --> PMM
    PROC --> SCHED
    SCHED --> SYNC
    SC --> IPC
```

### Design Principles

| Principle | Architectural Example |
|---|---|
| **Layer isolation** | EXT2 accesses storage through the block-device interface rather than depending directly on the RAM disk implementation |
| **Protocol independence** | IPv4 uses ARP and the Ethernet layer through their interfaces rather than constructing device-specific frames |
| **Ownership clarity** | Socket receive queues own queued datagrams and release them when consumed |
| **Hardware abstraction** | Network protocol implementations depend on the network-device interface, not a specific physical NIC |
| **Explicit interfaces** | Kernel services are exposed through defined system calls and subsystem headers |
| **Incremental validation** | New functionality is introduced alongside focused kernel or userspace tests |

---

## Current Status

The tables below distinguish source implementation from completeness and testing. A feature having code in the repository does not automatically imply full POSIX compatibility, production reliability, or comprehensive validation.

### Kernel Core

| Feature | Implementation Status |
|---|:---:|
| 32-bit x86 protected-mode boot | Implemented |
| GDT / TSS / IDT | Implemented |
| PIC and timer interrupt handling | Implemented |
| Physical memory manager | Implemented |
| Virtual memory manager | Implemented |
| Per-process address spaces | Implemented |
| Page fault handling | Implemented |
| Demand paging | Implemented |
| Copy-on-write address-space cloning | Prototype implemented |
| Ring 3 userspace execution | Implemented |
| Process creation and destruction | Implemented |
| Process `fork` / `waitpid` path | Implemented |
| ELF32 executable loading | Implemented |
| Timer-driven round-robin scheduler | Implemented |
| Kernel threads | Implemented |
| Thread cloning and TLS setup | Implemented |
| Spinlocks | Implemented |
| Mutexes | Implemented |
| Wait queues | Implemented |
| Futex wait/wake operations | Implemented |
| System-call dispatch | Implemented |
| Userspace memory validation | Implemented |
| `copy_from_user` / `copy_to_user` | Implemented |
| IPC pipes | Implemented |

The scheduler currently uses a fixed-size ready queue and timer-driven round-robin selection. It is an experimental scheduling implementation rather than a feature-complete scheduler with advanced policies or SMP scheduling.

The virtual-memory implementation includes per-process page directories, demand paging, and copy-on-write-related paths. Further work is required around memory-management robustness and lifecycle handling.

### Virtual File System & Storage

| Feature | Implementation Status |
|---|:---:|
| VFS abstraction layer | Implemented |
| File objects and descriptor tables | Implemented |
| `open`, `read`, `write`, `close`, `lseek` | Implemented |
| `dup` / `dup2` | Implemented |
| Mount / unmount interface | Implemented |
| RAMFS | Implemented |
| Device filesystem | Implemented |
| Generic block-device interface | Implemented |
| Byte-to-block translation | Implemented |
| Read-modify-write block operations | Implemented |
| RAM disk driver | Implemented |
| IPC pipes through the VFS | Implemented |

The storage architecture separates filesystem operations from the underlying block-device implementation.

This allows filesystems such as EXT2 to access storage through a common block-device interface without depending on the RAM disk's internal mechanisms.

### EXT2 Filesystem

Atlas contains an incrementally developed writable EXT2 implementation.

The implementation currently supports direct and singly-indirect data block mapping. Double and triple indirection are not implemented.

| Feature | Implementation Status |
|---|:---:|
| Superblock validation | Implemented |
| Filesystem geometry and group metadata | Implemented |
| Directory traversal and lookup | Implemented |
| Direct-block file reads | Implemented |
| Singly-indirect file reads | Implemented |
| Block allocation | Implemented |
| Inode allocation | Implemented |
| Regular file writes and growth | Implemented |
| File creation through `O_CREAT` | Implemented |
| Directory creation (`mkdir`) | Implemented |
| `.` and `..` directory entries | Implemented |
| EXT2 metadata synchronization | Implemented |
| File deletion (`unlink`) in filesystem/VFS backend | Implemented |
| File block and inode reclamation | Implemented for supported block mapping |
| Active-file unlink protection | Implemented for the current prototype |
| Unlink behavior across remount | Covered by in-kernel tests |
| Directory removal (`rmdir`) | Planned |
| Rename | Planned |
| Double-indirect blocks | Planned |
| Triple-indirect blocks | Planned |

**Important interface distinction:** `unlink` exists in the EXT2/VFS backend and is exercised through kernel-level tests. It is not currently registered as a userspace system call. Likewise, the presence of a VFS `mkdir` backend does not establish a userspace `mkdir` interface.

The current EXT2 implementation is limited by its block-mapping support and should not be described as a complete EXT2 implementation.

### Networking

Atlas contains a layered networking stack designed to separate packet processing, network protocols, and socket operations.

```mermaid
graph LR
    A["Userspace<br/>socket() · bind() · sendto() · recvfrom()"]
    B["Socket API"]
    C["UDP"]
    D["IPv4"]
    E["ARP"]
    F["ICMP"]
    G["Ethernet"]
    H["Network Device"]
    I["dummy0"]

    A --> B --> C --> D
    D --> E
    D --> F
    E --> G
    F --> G
    G --> H --> I
```

| Feature | Implementation Status |
|---|:---:|
| Packet-buffer abstraction | Implemented |
| Packet push / pull / put operations | Implemented |
| Network-device abstraction | Implemented |
| Dummy NIC (`dummy0`) | Implemented |
| Ethernet framing and parsing | Implemented |
| MAC-address filtering | Implemented |
| ARP requests and replies | Implemented |
| ARP cache | Implemented |
| IPv4 framing and validation | Implemented |
| IPv4 checksum | Implemented |
| IPv4 protocol demultiplexing | Implemented |
| ICMP Echo Request / Reply | Implemented |
| UDP packet processing | Implemented |
| UDP pseudo-header checksum | Implemented |
| UDP port dispatch | Implemented |
| Socket abstraction | Implemented |
| Socket receive queues | Implemented |
| Blocking `recvfrom` using wait queues | Implemented |
| Socket / file descriptor integration | Implemented |
| Userspace `socket()` | Implemented |
| Userspace `bind()` | Implemented |
| Userspace `sendto()` | Implemented |
| Userspace `recvfrom()` | Implemented |
| TCP | Planned |
| Loopback interface | Planned |
| Routing table | Planned |
| Physical NIC driver | Planned |

> [!NOTE]
> The current network stack uses the dummy network device (`dummy0`) for deterministic kernel-level experiments. This allows packet injection and transmission-path testing without requiring a physical NIC driver. The repository does not yet contain a general-purpose hardware network driver.

The socket implementation currently supports IPv4 datagram sockets (`AF_INET` / `SOCK_DGRAM`). It should not be presented as a complete BSD socket API.

---

## Userspace Runtime

Atlas includes a separate userspace runtime intended to provide a stable interface between applications and the kernel.

The runtime is divided into three main components.

### 1. C Runtime Startup

**Location:** `runtime/crt/`

The CRT provides the initial userspace startup path and system-call assembly interface.

Its responsibilities include:

- Entry into the userspace runtime.
- Startup initialization.
- Initial application handoff.
- Low-level system-call transitions.

### 2. libatlas

**Location:** `runtime/libatlas/`

`libatlas` contains Atlas-specific userspace wrappers and runtime functionality.

The source tree includes:

| Subsystem | Source Coverage |
|---|---|
| Process | `fork`, `execve`, `waitpid`, `getpid`, `kill`, `exit` wrapper sources |
| Memory | `mmap`, `munmap`, `mprotect`, `brk`, allocation |
| Filesystem | `open`, `read`, `write`, `close`, `lseek` |
| Initialization | Runtime initialization and `getauxval` |
| Threading | Thread creation and TLS management |
| Networking | Socket wrapper source |

The existence of a wrapper does not necessarily mean that the corresponding ABI is complete or that every operation is supported by the current kernel syscall table.

### 3. Freestanding libc

**Location:** `runtime/libc/`

The libc implementation contains a subset of conventional C runtime functionality.

The source includes:

- Memory operations.
- String operations.
- Standard integer and utility functions.
- Character classification.
- Basic formatted output.
- File-based standard I/O.
- Environment handling.
- Allocation support.
- Thread and pthread-related components.

This is a partial freestanding libc implementation, not a complete glibc or musl replacement.

### Threading and Synchronization

The userspace runtime includes experimental pthread functionality backed by Atlas thread creation, TLS setup, and futex operations.

The source tree contains:

- `pthread_create`
- `pthread_join`
- Mutex operations
- Condition-variable operations
- Thread startup wrappers
- Thread-local storage allocation

The pthread implementation remains experimental. For example, direct `pthread_exit` handling and full POSIX behavior require further work.

### Userspace ABI Documentation

**Location:** `docs/userspace-abi/`

The repository includes a userspace ABI specification covering:

- Process interfaces.
- Loader interfaces.
- Memory interfaces.
- Thread interfaces.
- TLS.
- Signals.
- vDSO design.
- ABI versioning.

The ABI documents are marked frozen, but the implementation-status document still identifies several runtime components as not started. That status does not reflect all of the source files now present in the repository.

The ABI specification and implementation should therefore be treated separately: some interfaces have corresponding code, some are partial, and others remain design specifications.

---

## Milestones

Atlas has developed through two broad stages:

- **Milestone 1:** Establish the kernel, storage, and basic networking subsystems.
- **Milestone 2:** Consolidate the system into a more coherent operating-system substrate with a more complete userspace and hardware-independent abstractions.

The following table preserves the original milestone numbering.

```mermaid
gantt
    title Atlas Development Milestones
    dateFormat X
    axisFormat %s

    section Storage
    Block Device Layer           :done, 1, 2
    EXT2 Read-Only               :done, 2, 3
    EXT2 Metadata Allocation     :done, 3, 4
    EXT2 File Writes             :done, 4, 5
    EXT2 File Creation           :done, 5, 6
    EXT2 Directory Creation      :done, 6, 7
    EXT2 Unlink                  :done, 7, 8

    section Networking
    Network Device Layer         :done, 8, 9
    Ethernet                     :done, 9, 10
    ARP                          :done, 10, 11
    IPv4                         :done, 11, 12
    ICMP                         :done, 12, 13
    UDP                          :done, 13, 14
    Socket API                   :done, 14, 15
```

| Phase | Subsystem | Description | Status |
|:---:|---|---|:---:|
| 15 | Storage | Generic block-device layer | Implemented |
| 16 | Filesystem | EXT2 read-only filesystem foundation | Implemented |
| 17A | Filesystem | EXT2 metadata allocation | Implemented |
| 17B | Filesystem | EXT2 regular file writes | Implemented |
| 17C | Filesystem | EXT2 file creation (`O_CREAT`) | Implemented |
| 17D | Filesystem | EXT2 directory creation (`mkdir`) | Implemented |
| 17E | Filesystem | EXT2 unlink and file reclamation | Implemented |
| 18A | Networking | Network-device layer | Implemented |
| 18B | Networking | Ethernet framing | Implemented |
| 18C | Networking | ARP | Implemented |
| 18D | Networking | IPv4 | Implemented |
| 18E | Networking | ICMP | Implemented |
| 18F | Networking | UDP | Implemented |
| 18G | Networking | Socket API | Implemented |

---

## Building

### Prerequisites

The current project uses a freestanding 32-bit GCC toolchain and GNU assembler.

Required tools include:

- `gcc` with 32-bit compilation support (`-m32`), plus GNU `as`, `ld`, and `ar`.
- GNU `make` >= 4.3 (grouped target `&:` support).
- `xxd`.
- `grub2-mkrescue` (or `grub-mkrescue`) and `xorriso`.
- `qemu-system-i386`.
- `mke2fs`, `debugfs`, and `e2fsck` (`e2fsprogs`) — used by `scripts/build_ext2.sh` to generate and verify the embedded EXT2 image.
- *(Optional AArch64 bring-up targets only)* `aarch64-linux-gnu-gcc`, `aarch64-linux-gnu-readelf`, `llvm-objcopy`, `clang`, `qemu-system-aarch64`.

Verify your environment with:

```bash
make check-deps
```

### Clone & Submodule Initialization

Atlas tracks the Aether dynamic linker (`runtime/ld`) as a pinned Git submodule in `.gitmodules`:

```bash
git clone https://github.com/nevinshine/atlas.git
cd atlas
git submodule update --init runtime/ld
```

> **Pinned Aether commit:** `runtime/ld` is pinned to `067b86378805edb7dde0a2189e9d3996e73c928d` (published on branch `stabilize/atlas-m1` at `https://github.com/nevinshine/aether.git`). Known deferred Aether limitations:
> - `host_set_tls_base` (Atlas syscall 15) is not yet wired (`platform_caps.has_tls = false`).
> - i386 lazy-binding trampoline (`core/trampoline.S`) is `hlt` (unsupported); `R_386_JMP_SLOT` is resolved eagerly at load time (pass 3).
> - `platform/atlas/main.c` opens `argv[0]` rather than `AT_EXECFN`, and duplicates `platform/linux/main.c`.
> - ELF32 security/multi-target follow-up hardening is tracked separately from Milestone 1.

To clean only the Aether submodule build outputs separately from the root build:

```bash
make clean-aether
```

### Build

From the repository root:

```bash
make -j$(nproc)
```

For a clean rebuild (`make clean` removes generated `kernel/aether_blob.h`, `aether_bin`, embedded userspace/EXT2 headers, runtime archives, and kernel objects without modifying `runtime/ld` or unrelated files):

```bash
make clean && make -j$(nproc)
```

The root Makefile produces:

```text
atlas.bin
atlas.iso
```

### Run in QEMU

```bash
qemu-system-i386 -cdrom atlas.iso -serial stdio
```

The Makefile also defines a QEMU target:

```bash
make qemu
```

### Serial Logging

```bash
qemu-system-i386 \
    -cdrom atlas.iso \
    -serial file:serial.log \
    -display none \
    -no-reboot \
    -device isa-debug-exit,iobase=0xf4,iosize=0x04
```

### `libc` Tests

`runtime/libc/tests/Makefile` explicitly separates two test targets (writing outputs under `build/`, never relying on stale prebuilt binaries):

```bash
# 1. Host-side smoke tests (native host libc — does NOT validate Atlas i386 libc.a)
make -C runtime/libc/tests run-host-tests

# 2. Atlas i386 freestanding ELF32 tests (compiles & links against Atlas libc.a + libatlas.a)
#    Requires -m32 freestanding compiler support. Build success verifies linking only,
#    NOT runtime execution under Atlas.
make -C runtime/libc/tests atlas-i386-tests
```

### Deterministic EXT2 Image Generation

`scripts/build_ext2.sh` builds the 1 MiB EXT2 image inside an isolated `mktemp -d` directory with `trap` cleanup, fixed UUID and directory hash seed (`00000000-0000-4000-8000-000000000001`), `E2FSPROGS_FAKE_TIME=${SOURCE_DATE_EPOCH:-1700000000}`, and normalized input timestamps, then verifies the image with `e2fsck -fn` before emitting `tests/userspace/ext2_blob.h` atomically.

---

## Repository Structure

The following reflects the current source organization.

```text
atlas/
├── kernel/
│   ├── arch/x86/
│   │   ├── gdt.c
│   │   ├── idt.c
│   │   ├── pic.c
│   │   ├── switch.s
│   │   └── interrupt.s
│   │
│   ├── drivers/
│   │   ├── console.c
│   │   ├── serial.c
│   │   ├── timer.c
│   │   └── ramdisk.c
│   │
│   ├── fs/
│   │   ├── vfs.c
│   │   ├── ramfs.c
│   │   ├── devfs.c
│   │   ├── block.c
│   │   ├── ext2.c
│   │   └── pipe.c
│   │
│   ├── net/
│   │   ├── net.c
│   │   ├── dummy_nic.c
│   │   ├── ethernet.c
│   │   ├── arp.c
│   │   ├── ipv4.c
│   │   ├── icmp.c
│   │   ├── udp.c
│   │   └── socket.c
│   │
│   ├── scheduler/
│   │   ├── process.c
│   │   ├── thread.c
│   │   ├── scheduler.c
│   │   ├── sleep.c
│   │   └── kthread.c
│   │
│   ├── sync/
│   │   ├── spinlock.c
│   │   ├── mutex.c
│   │   └── waitqueue.c
│   │
│   ├── pmm.c
│   ├── vmm.c
│   ├── syscall.c
│   ├── uaccess.c
│   ├── exec.c
│   ├── futex.c
│   ├── device.c
│   ├── heap.c
│   ├── kernel.c
│   └── aether_blob.h
│
├── include/
│   ├── arch/x86/
│   ├── atlas/
│   ├── drivers/
│   ├── kernel/
│   │   ├── fs/
│   │   ├── net/
│   │   ├── scheduler/
│   │   └── sync/
│   └── lib/
│
├── runtime/
│   ├── crt/
│   ├── libatlas/
│   │   ├── include/
│   │   └── src/
│   └── libc/
│       ├── include/
│       ├── src/
│       └── tests/
│
├── tests/
│   ├── userspace_apps/
│   └── userspace/
│
├── scripts/
│   └── build_ext2.sh
│
├── docs/
│   ├── adr/
│   ├── userspace-abi/
│   ├── memory_layout.md
│   ├── PHILOSOPHY.md
│   ├── ROADMAP.md
│   └── status.md
│
├── Makefile
├── linker.ld
├── grub.cfg
└── .gitignore
```

The `tests/userspace/` directory contains generated binary-to-header artifacts used to embed test applications into the kernel image. The application source code lives under `tests/userspace_apps/`.

---

## Testing

Atlas uses a combination of kernel boot-time tests, injected packet tests, and separate libc test programs.

There is currently no root-level `make test` target. Kernel tests are invoked by the boot path and report results through the kernel logging system.

### Kernel and Filesystem Tests

The kernel initialization code includes tests for:

- Address-space isolation between processes.
- EXT2 directory creation and directory-entry handling.
- EXT2 rollback behavior.
- EXT2 `unlink` behavior.
- Inode and block reclamation.
- File deletion and remount persistence.
- Rejection of attempts to unlink directories.
- Protection against unlinking active files in the tested path.

The EXT2 unlink tests include a larger file case that exercises reclamation across direct and singly-indirect data blocks.

### Networking Tests

The kernel boot path contains packet-level tests for:

| Layer | Test Coverage |
|---|---|
| ARP | Request transmission, cache updates, replies, truncated-frame rejection |
| IPv4 | Header validation, checksum, protocol dispatch, packet rejection |
| ICMP | Echo Request / Reply, invalid checksum, unsupported message handling |
| UDP | Valid packet reception, checksum validation, invalid length and truncation handling |
| Sockets | Receive queues, blocking receive, packet injection, queue limits |

These tests use the dummy network device, not a physical Ethernet NIC.

### Userspace Integration

The kernel embeds test applications in RAMFS and contains a userspace execution path.

The current boot path launches `/bin/socktest` and uses a kernel-side injector thread to send test UDP packets to the dummy interface.

Other userspace applications are included as build inputs and embedded blobs, including programs for:

- File operations.
- Memory tests.
- Page faults.
- Threads and pthread behavior.
- Pipes.
- Block-device and filesystem tests.
- Socket tests.

Their existence in the source tree does not mean every application is automatically executed by the current boot path.

### Synchronization Tests

The kernel starts multiple threads that contend for a mutex and enter and leave critical sections, exercising the scheduler and blocking synchronization path.

### libc Unit Tests

The libc component has its own test Makefile:

```bash
make -C runtime/libc/tests
make -C runtime/libc/tests run
```

These tests cover selected libc functions, including memory, strings, formatted output, standard I/O, environment handling, allocation, and utility functions.

They are separate from the kernel's QEMU boot-time tests.

---

## Development Philosophy

Atlas follows a research-oriented development process based on explicit subsystem boundaries.

- **Incremental design** — implement a subsystem in focused milestones rather than introducing large, tightly coupled changes.
- **Layer isolation** — higher-level interfaces should not depend unnecessarily on lower-level implementation details.
- **Explicit ownership** — memory regions, buffers, file references, and lifecycle transitions should have identifiable owners.
- **Defensive validation** — validate inputs at boundaries between kernel, userspace, filesystem, and network components.
- **Hardware independence** — separate the protocol and policy mechanisms from individual device implementations.
- **ABI-first development** — document interface contracts before treating them as stable.
- **Measurable performance** — justify optimizations with measurements rather than assumptions.
- **Test-driven milestones** — introduce focused tests alongside new functionality.
- **Documentation as architecture** — distinguish an architectural specification from source implementation and tested behavior.

---

## Roadmap

Atlas has established a foundation for further operating-system development. The next stage focuses on completing existing abstractions, improving userspace, and reducing dependence on QEMU-specific testing mechanisms.

### 19 — Networking Hardware & Core Completion

**19A — Loopback Interface**

Implement a loopback network device (`lo0`) to provide a permanent regression environment that does not depend on emulator packet injection.

**19B — Routing Table**

Introduce destination, netmask, gateway, device, and metric-based routing so that IPv4 transmission is not tied to a single network interface.

**19C — Real NIC Driver**

Implement a physical NIC driver, such as Intel e1000, covering PCI discovery, device registers, TX/RX descriptor rings, initialization, and interrupt handling.

### 20 — Complete the Writable Filesystem

**20A — Userspace `unlink()` Integration**

Expose the existing EXT2/VFS unlink operation through a carefully defined userspace syscall and runtime interface.

**20B — `rmdir()`**

Implement directory removal with empty-directory validation and correct handling of `.` and `..`.

**20C — `rename()`**

Implement namespace changes across directory boundaries, including proper source and destination handling.

**20D — EXT2 Double/Triple Indirection**

Extend the existing block mapper to support doubly- and triply-indirect block pointers, enabling larger files.

### 21 — Kernel Networking: TCP

**21A — TCP Core**

Introduce the TCP socket and segment structures and the TCP state machine.

**21B — Connection Establishment**

Implement the three-way handshake and connection lifecycle.

**21C — Reliable Data Transfer**

Implement acknowledgements, receiving windows, retransmission, and duplicate handling.

**21D — TCP Socket API**

Expose `listen()`, `accept()`, `connect()`, `send()`, and `recv()` through the userspace interface.

### 22 — Userspace Foundation

**22A — Shell**

Develop an Atlas shell with basic builtins and command execution.

**22B — Core Utilities**

Move toward independently executed userspace utilities instead of relying primarily on kernel-embedded test applications.

**22C — Networking Utilities**

Develop tools such as `ping`, `udp-send`, `ifconfig`, and `ip` to exercise the networking stack.

### 23 — Kernel Infrastructure Upgrade

**23A — Memory Management**

Improve heap allocation, page allocation efficiency, and memory-debugging infrastructure. Investigate slab or object allocation.

**23B — Buffer / Cache Layer**

Introduce buffer caching, dirty tracking, and writeback behavior to reduce direct synchronous block operations.

**23C — Kernel Diagnostics**

Improve panic handling, assertions, stack traces, memory diagnostics, and structured subsystem logging.

### 24 — Hardware and Boot Environment

**24A — Hardware Discovery**

Reduce dependency on emulator-specific assumptions through ACPI, PCI enumeration, interrupt-controller refinement, and storage-device exploration.

---

## Long-Term Direction

The long-term objective is to evolve Atlas into a more complete experimental operating system with:

- A stable kernel/userspace ABI.
- A more mature process and thread model.
- A complete virtual filesystem and writable storage stack.
- TCP and a hardware-backed network-device layer.
- A usable shell and standalone userspace utilities.
- More robust memory allocation and diagnostics.
- Better hardware discovery and platform independence.

Atlas remains a systems research project. Its value lies in the engineering of the abstractions themselves, the interactions between them, and the evidence gathered while bringing the system together.

---

<p align="center">
  <b>Atlas</b><br>
  <em>Building an operating system, one boundary at a time.</em>
</p>
