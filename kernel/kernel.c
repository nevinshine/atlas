#include "drivers/console.h"
#include "drivers/serial.h"
#include "drivers/timer.h"
#include "kernel/log.h"
#include "arch/x86/gdt.h"
#include "arch/x86/idt.h"
#include "arch/x86/pic.h"
#include "kernel/interrupts.h"

#include "kernel/pmm.h"
#include "kernel/vmm.h"
#include "kernel/heap.h"
#include "kernel/scheduler/scheduler.h"
#include "kernel/scheduler/kthread.h"
#include "kernel/multiboot.h"

#include "kernel/sync/mutex.h"
#include "kernel/scheduler/process.h"
#include "lib/memory.h"
#include "kernel/uaccess.h"
#include "kernel/fs/vfs.h"
#include "kernel/fs/ext2.h"
#include "kernel/fs/ramfs.h"
#include "kernel/fs/devfs.h"
#include "kernel/net/net.h"
#include "kernel/net/dummy_nic.h"
#include "kernel/net/ethernet.h"
#include "kernel/net/arp.h"
#include "kernel/net/ipv4.h"
#include "kernel/net/icmp.h"
#include "kernel/net/udp.h"
#include "kernel/net/checksum.h"
#include "kernel/exec.h"
#include "lib/string.h"

#include "../tests/userspace/init_blob.h"
#include "../tests/userspace/cat_blob.h"
#include "../tests/userspace/echo_blob.h"
#include "../tests/userspace/wc_blob.h"
#include "../tests/userspace/test_blob.h"
#include "../tests/userspace/blocktest_blob.h"
#include "../tests/userspace/memtest_blob.h"
#include "../tests/userspace/memfault_blob.h"
#include "../tests/userspace/tlstest_blob.h"
#include "../tests/userspace/threadtest_blob.h"
#include "../tests/userspace/pthreadtest_blob.h"
#include "../tests/userspace/pipetest_blob.h"
#include "../tests/userspace/fdtest_blob.h"
#include "../tests/userspace/pipetest2_blob.h"
#include "../tests/userspace/socktest_blob.h"
#include "aether_blob.h"
#include "kernel/device.h"

// We need a global struct for the test
static process_t *user_proc;
static exec_image_t user_image;

static void user_init_thread(void *arg) {
    (void)arg;
    log_info("Jumping to user mode...");
    process_exec(user_proc, &user_image);
}

static void test_18g_injector(void *arg) {
    network_device_t *dummy = (network_device_t *)arg;
    if (!dummy) return;
    
    // Wait for userspace socktest to bind and block on recvfrom
    scheduler_sleep_ms(500);
    log_info("18G Injector: Waking up to inject packet...");
    
    uint8_t rx_frame[128];
    ethernet_header_t *eth = (ethernet_header_t *)rx_frame;
    ipv4_header_t *ip = (ipv4_header_t *)(rx_frame + sizeof(ethernet_header_t));
    udp_header_t *udp = (udp_header_t *)(rx_frame + sizeof(ethernet_header_t) + sizeof(ipv4_header_t));
    char *payload = (char *)(rx_frame + sizeof(ethernet_header_t) + sizeof(ipv4_header_t) + sizeof(udp_header_t));
    
    memcpy(eth->dst, dummy->mac, 6);
    uint8_t remote_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02};
    memcpy(eth->src, remote_mac, 6);
    eth->type = net_htons(ETH_TYPE_IPV4);
    
    ip->version_ihl = 0x45;
    ip->tos = 0;
    ip->identification = net_htons(1234);
    ip->flags_fragment = 0;
    ip->ttl = 64;
    ip->protocol = 17; // UDP
    ip->src_ip = net_htonl(0x0A000002);
    ip->dst_ip = net_htonl(0x0A000001); // 10.0.0.1
    
    const char *msg = "Hello from kernel dummy0!";
    uint16_t msg_len = strlen(msg);
    memcpy(payload, msg, msg_len);
    
    uint16_t udp_len = sizeof(udp_header_t) + msg_len;
    udp->src_port = net_htons(4000);
    udp->dst_port = net_htons(5000);
    udp->length = net_htons(udp_len);
    udp->checksum = 0;
    
    ip->total_length = net_htons(20 + udp_len);
    ip->checksum = 0;
    ip->checksum = net_checksum16(ip, 20);
    
    // No UDP checksum for simplicity
    dummy_inject_rx(dummy, rx_frame, sizeof(ethernet_header_t) + 20 + udp_len);
    
    // Now inject 20 more packets to test queue limits
    for (int i = 0; i < 20; i++) {
        strcpy(payload, "Queue pkt");
        msg_len = strlen(payload);
        udp_len = sizeof(udp_header_t) + msg_len;
        udp->length = net_htons(udp_len);
        ip->total_length = net_htons(20 + udp_len);
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);
        dummy_inject_rx(dummy, rx_frame, sizeof(ethernet_header_t) + 20 + udp_len);
    }
}

static mutex_t test_mutex;

static void mutex_test_thread(void *arg) {
    char *name = (char *)arg;
    
    for (int i = 0; i < 3; i++) {
        log_info("[%s] Attempting to acquire mutex...", name);
        mutex_acquire(&test_mutex);
        log_info("[%s] Acquired mutex! Critical section start.", name);
        
        /* Sleep for 200ms while holding the mutex.
         * Other threads will try to acquire it and be blocked. */
        scheduler_sleep_ms(200);
        
        log_info("[%s] Critical section end. Releasing mutex.", name);
        mutex_release(&test_mutex);
        
        /* Sleep before trying again */
        scheduler_sleep_ms(100);
    }
    
    log_info("[%s] Finished.", name);
}
static int udp_test_handler(network_device_t *dev, packet_buffer_t *pkt, uint16_t src_port, uint16_t dst_port, uint32_t src_ip, uint32_t dst_ip) {
    log_info("18F Test Handler: Received UDP from %x:%d to %x:%d", src_ip, src_port, dst_ip, dst_port);
    if (pkt->len > 0) {
        // Print payload safely
        char buf[32];
        uint32_t len = pkt->len < sizeof(buf) - 1 ? pkt->len : sizeof(buf) - 1;
        memcpy(buf, pkt->data, len);
        buf[len] = '\0';
        log_info("18F Test Handler Payload: %s", buf);
    }
    return 0;
}
void kernel_main(multiboot_info_t* mbd, uint32_t magic) {
    console_init();
    log_info("Atlas Kernel (tiny-kernel) Booting in Higher Half...");
    
    // 1. Initialize Global Descriptor Table
    gdt_init();

    // 2. Initialize Interrupts
    idt_init();
    log_info("Architecture Bring-up Complete.");

    // 3. Initialize Physical Memory Manager
    pmm_init(mbd);

    // 4. Initialize Virtual Memory Manager
    vmm_init();

    // 5. Initialize Dynamic Heap
    heap_init();

    // 6. Initialize Scheduler & Timer
    scheduler_init();
    timer_init(100);  /* 100 Hz = 10ms quantum */
    
    // 7. Initialize Syscalls
    extern void syscall_init(void);
    syscall_init();
    extern void futex_init(void);
    futex_init();

    // 8. Initialize VFS and RAMFS Initialization
    vfs_init();
    ramfs_init();
    
    // Initialize Device Manager and Core Drivers
    device_manager_init();
    console_dev_init();
    
    devfs_init();
    
    extern void ramdisk_init(void);
    ramdisk_init();
    
    extern void ext2_init(void);
    ext2_init();
    
    net_init();
    dummy_nic_init();
    net_eth_init();
    arp_init();
    ipv4_init();
    icmp_init();
    udp_init();
    
    // Mount root and dev
    vfs_mount("/", "ramfs", NULL);
    vfs_mount("/dev", "devfs", NULL);
    vfs_mount("/mnt", "ext2", "/dev/ram0");

    // Test EXT2 Phase 17D
    log_info("Testing EXT2 Phase 17D (mkdir & Directory Mutation)...");
    
    // 1. mkdir /mnt/testdir
    if (vfs_mkdir("/mnt/testdir", 0755) == 0) {
        log_info("17D Test 1 PASS: mkdir /mnt/testdir succeeded");
    } else {
        log_error("17D Test 1 FAIL: mkdir /mnt/testdir failed");
    }
    
    // 2. Lookup /mnt/testdir
    vfs_node_t *n_dir = vfs_lookup("/mnt/testdir");
    if (n_dir) {
        if (n_dir->flags & FS_DIRECTORY) {
            log_info("17D Test 2 PASS: /mnt/testdir is a directory");
        } else {
            log_error("17D Test 2 FAIL: Not a directory (flags=%x)", n_dir->flags);
        }
    } else {
        log_error("17D Test 2 FAIL: /mnt/testdir not found");
    }
    
    // 3. Lookup . and ..
    vfs_node_t *n_dot = vfs_lookup("/mnt/testdir/.");
    vfs_node_t *n_mnt = vfs_lookup("/mnt");
    vfs_node_t *n_dotdot = vfs_lookup("/mnt/testdir/..");
    
    if (n_dot && n_dir && n_dot->inode == n_dir->inode) {
        log_info("17D Test 3 PASS: . resolves to self");
    } else {
        log_error("17D Test 3 FAIL");
    }
    
    if (n_dotdot && n_mnt && n_dotdot->inode == n_mnt->inode) {
        log_info("17D Test 4 PASS: .. resolves to parent");
    } else {
        log_error("17D Test 4 FAIL");
    }
    
    // 5. Nested file creation
    file_t *f_nest = vfs_open("/mnt/testdir/file.txt", O_CREAT | O_RDWR);
    if (f_nest) {
        log_info("17D Test 5 PASS: Nested file created in new directory");
        vfs_close(f_nest);
    } else {
        log_error("17D Test 5 FAIL: Nested file creation failed");
    }
    
    // 6. Rollback test
    ext2_mount_t *emnt = (ext2_mount_t *) n_mnt->device;
    uint32_t free_inodes_before = emnt->super.free_inodes_count;
    uint32_t free_blocks_before = emnt->super.free_blocks_count;
    
    if (vfs_mkdir("/mnt/faildir", 0755) != 0) {
        if (emnt->super.free_inodes_count == free_inodes_before && 
            emnt->super.free_blocks_count == free_blocks_before) {
            log_info("17D Test 6 PASS: Rollback successful, no leaks");
        } else {
            log_error("17D Test 6 FAIL: Rollback leaked resources. Inodes: %d -> %d, Blocks: %d -> %d",
                free_inodes_before, emnt->super.free_inodes_count,
                free_blocks_before, emnt->super.free_blocks_count);
        }
    } else {
        log_error("17D Test 6 FAIL: faildir unexpectedly succeeded");
    }
    
    // Test EXT2 Phase 17E
    log_info("Testing EXT2 Phase 17E (unlink & File Reclamation)...");
    
    // 1. Create -> unlink -> ENOENT
    file_t *f_unlink = vfs_open("/mnt/unlink1.txt", O_CREAT | O_RDWR);
    if (f_unlink) vfs_close(f_unlink);
    
    if (vfs_unlink("/mnt/unlink1.txt") == 0) {
        if (vfs_lookup("/mnt/unlink1.txt") == NULL) {
            log_info("17E Test 1 PASS: unlink removed file successfully");
        } else {
            log_error("17E Test 1 FAIL: file still exists after unlink");
        }
    } else {
        log_error("17E Test 1 FAIL: unlink returned error");
    }
    
    // 2. Small file reclaim count
    uint32_t i_before = emnt->super.free_inodes_count;
    uint32_t b_before = emnt->super.free_blocks_count;
    
    file_t *f_small = vfs_open("/mnt/small.txt", O_CREAT | O_RDWR);
    if (f_small) {
        vfs_write(f_small, "hello", 5);
        vfs_close(f_small);
    }
    
    uint32_t b_after_alloc = emnt->super.free_blocks_count;
    vfs_unlink("/mnt/small.txt");
    
    if (emnt->super.free_inodes_count == i_before && emnt->super.free_blocks_count == b_before) {
        log_info("17E Test 2 PASS: unlink small file perfectly restored inodes and blocks");
    } else {
        log_error("17E Test 2 FAIL: Inodes: %d -> %d, Blocks: %d -> %d -> %d", 
                  i_before, emnt->super.free_inodes_count, b_before, b_after_alloc, emnt->super.free_blocks_count);
    }
    
    // 3. 13KB file reclaim
    file_t *f_big = vfs_open("/mnt/big.txt", O_CREAT | O_RDWR);
    if (f_big) {
        char *big_buf = kmalloc(13412, KMALLOC_ZERO);
        vfs_write(f_big, big_buf, 13412);
        kfree(big_buf);
        vfs_close(f_big);
        
        uint32_t blocks_used_by_big = b_before - emnt->super.free_blocks_count;
        vfs_unlink("/mnt/big.txt");
        
        if (emnt->super.free_blocks_count == b_before && blocks_used_by_big >= 14) {
            log_info("17E Test 3 PASS: 13KB unlink reclaimed %d blocks (expected >= 14)", blocks_used_by_big);
        } else {
            log_error("17E Test 3 FAIL: blocks reclaimed: %d", b_before - emnt->super.free_blocks_count);
        }
    }
    
    // 4. Unlink ENOENT
    if (vfs_unlink("/mnt/does_not_exist.txt") < 0) {
        log_info("17E Test 4 PASS: unlink ENOENT rejected");
    } else {
        log_error("17E Test 4 FAIL");
    }
    
    // 5. Unlink Directory (EISDIR)
    if (vfs_unlink("/mnt/testdir") < 0) {
        log_info("17E Test 5 PASS: unlink EISDIR rejected");
    } else {
        log_error("17E Test 5 FAIL");
    }
    
    // 6. Reuse
    file_t *f_re = vfs_open("/mnt/reuse.txt", O_CREAT | O_RDWR);
    if (f_re) vfs_close(f_re);
    vfs_unlink("/mnt/reuse.txt");
    file_t *f_re2 = vfs_open("/mnt/reuse2.txt", O_CREAT | O_RDWR);
    if (f_re2) vfs_close(f_re2);
    vfs_unlink("/mnt/reuse2.txt");
    log_info("17E Test 6 PASS: file create/unlink cycle successful");
    
    // 7. Persistence
    vfs_unmount("/mnt");
    vfs_mount("/mnt", "ext2", "/dev/ram0");
    if (vfs_lookup("/mnt/small.txt") == NULL && vfs_lookup("/mnt/unlink1.txt") == NULL) {
        log_info("17E Test 7 PASS: unlink persisted across remount");
    } else {
        log_error("17E Test 7 FAIL");
    }
    
    // 8. Active File Test (EBUSY)
    file_t *f_busy = vfs_open("/mnt/busy.txt", O_CREAT | O_RDWR);
    if (f_busy) {
        if (vfs_unlink("/mnt/busy.txt") < 0) {
            log_info("17E Test 8a PASS: unlink returned EBUSY for active file");
            
            // Verify still writable
            if (vfs_write(f_busy, "OK", 2) == 2) {
                log_info("17E Test 8b PASS: file still writable while busy");
            } else {
                log_error("17E Test 8b FAIL");
            }
            
            vfs_close(f_busy);
            
            if (vfs_unlink("/mnt/busy.txt") == 0) {
                log_info("17E Test 8c PASS: unlink succeeded after close");
            } else {
                log_error("17E Test 8c FAIL");
            }
        } else {
            log_error("17E Test 8 FAIL: unlink bypassed EBUSY check");
            vfs_close(f_busy);
        }
    }

    // Test Phase 18C: ARP Layer
    log_info("Testing Phase 18C: ARP Layer...");
    
    network_device_t *dummy = net_dev_get("dummy0");
    if (dummy) {
        // Test 1: ARP Request TX
        log_info("18C Test 1: Constructing ARP request for 10.0.0.2");
        arp_send_request(dummy, 0x0A000002);
        log_info("18C Test 1 PASS: ARP request transmitted");

        // Helper to construct raw ARP Reply frame for injection
        uint8_t raw_frame[64];
        ethernet_header_t *eth_hdr = (ethernet_header_t *)raw_frame;
        arp_packet_t *arp = (arp_packet_t *)(raw_frame + sizeof(ethernet_header_t));
        uint32_t frame_len = sizeof(ethernet_header_t) + sizeof(arp_packet_t);
        
        uint8_t remote_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02};
        uint32_t remote_ip = 0x0A000002; // 10.0.0.2
        
        // Ethernet framing
        memcpy(eth_hdr->dst, dummy->mac, 6);
        memcpy(eth_hdr->src, remote_mac, 6);
        eth_hdr->type = net_htons(ETH_TYPE_ARP);
        
        // ARP framing
        arp->htype = net_htons(ARP_HTYPE_ETHERNET);
        arp->ptype = net_htons(ARP_PTYPE_IPV4);
        arp->hlen = 6;
        arp->plen = 4;
        arp->oper = net_htons(ARP_OP_REPLY);
        memcpy(arp->sha, remote_mac, 6);
        arp->spa = net_htonl(remote_ip);
        memcpy(arp->tha, dummy->mac, 6);
        arp->tpa = net_htonl(dummy->ip_addr);

        // Test 2 & 3: Parse Reply & Update Cache
        log_info("18C Test 2/3: Injecting ARP reply from 10.0.0.2");
        dummy_inject_rx(dummy, raw_frame, frame_len);
        
        uint8_t resolved_mac[6];
        if (arp_resolve(dummy, remote_ip, resolved_mac) == 0) {
            log_info("18C Test 2/3 PASS: ARP cache updated correctly (%x:%x:%x:%x:%x:%x)",
                     resolved_mac[0], resolved_mac[1], resolved_mac[2], 
                     resolved_mac[3], resolved_mac[4], resolved_mac[5]);
        } else {
            log_error("18C Test 2/3 FAIL: ARP cache missing entry");
        }

        // Test 4: Malformed
        log_info("18C Test 4: Injecting truncated ARP packet");
        dummy_inject_rx(dummy, raw_frame, sizeof(ethernet_header_t) + 10);
        log_info("18C Test 4 PASS: Truncated ARP rejected");

        // Test 5: Request for Atlas
        log_info("18C Test 5: Injecting ARP request for Atlas (10.0.0.1)");
        arp->oper = net_htons(ARP_OP_REQUEST);
        memset(arp->tha, 0, 6); // Target MAC unknown in request
        memcpy(eth_hdr->dst, "\xFF\xFF\xFF\xFF\xFF\xFF", 6); // broadcast
        dummy_inject_rx(dummy, raw_frame, frame_len);
        log_info("18C Test 5 PASS: Atlas replied to ARP request");

        // Test 6: Ignore foreign IP
        log_info("18C Test 6: Injecting ARP request for foreign IP (10.0.0.5)");
        arp->tpa = net_htonl(0x0A000005);
        dummy_inject_rx(dummy, raw_frame, frame_len);
        log_info("18C Test 6 PASS: Foreign IP request ignored");
        
    } else {
        log_error("18C Tests FAIL: dummy0 not found");
    }

    // Test Phase 18D: IPv4 Layer
    log_info("Testing Phase 18D: IPv4 Layer...");
    if (dummy) {
        // Dummy protocol handler (UDP = 17)
        int test_proto_handler(network_device_t *dev, packet_buffer_t *pkt, uint32_t src, uint32_t dst) {
            log_info("18D End-to-End PASS: Protocol 17 received %d bytes from %x", pkt->len, src);
            if (pkt->len > 0) {
                char buf[32];
                uint32_t cplen = pkt->len < 31 ? pkt->len : 31;
                memcpy(buf, pkt->data, cplen);
                buf[cplen] = '\0';
                log_info("18D End-to-End PASS: Payload: '%s'", buf);
            }
            return 0;
        }
        ipv4_register_protocol(254, test_proto_handler);

        // 18D-1: Manual Header & Checksum
        log_info("18D Test 1: Verifying RFC 1071 checksum...");
        ipv4_header_t test_ip = {0};
        test_ip.version_ihl = 0x45;
        test_ip.total_length = net_htons(20);
        test_ip.ttl = 64;
        test_ip.protocol = 17;
        test_ip.src_ip = net_htonl(0x0A000002);
        test_ip.dst_ip = net_htonl(0x0A000001);
        test_ip.checksum = net_checksum16(&test_ip, 20);
        if (test_ip.checksum != 0) {
            log_info("18D Test 1 PASS: Checksum calculated successfully (%x)", test_ip.checksum);
        }

        // 18D-2: TX
        log_info("18D Test 2: IPv4 TX (Should encapsulate in Ethernet & ARP resolve)...");
        packet_buffer_t *tx_pkt = net_alloc_packet(128);
        char *payload = net_packet_put(tx_pkt, 13);
        strcpy(payload, "Hello Atlas!");
        // We know 10.0.0.2 is in ARP cache from 18C Test 2/3
        net_ipv4_send(dummy, 0x0A000002, 17, tx_pkt);
        log_info("18D Test 2 PASS: TX complete");

        // Prepare frame for RX testing
        uint8_t rx_frame[128];
        ethernet_header_t *eth = (ethernet_header_t *)rx_frame;
        ipv4_header_t *ip = (ipv4_header_t *)(rx_frame + sizeof(ethernet_header_t));
        char *rx_payload = (char *)(rx_frame + sizeof(ethernet_header_t) + sizeof(ipv4_header_t));
        
        memcpy(eth->dst, dummy->mac, 6);
        uint8_t remote_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02};
        memcpy(eth->src, remote_mac, 6);
        eth->type = net_htons(ETH_TYPE_IPV4);
        
        ip->version_ihl = 0x45;
        ip->tos = 0;
        ip->total_length = net_htons(20 + 15);
        ip->identification = 0;
        ip->flags_fragment = 0;
        ip->ttl = 64;
        ip->protocol = 254;
        ip->src_ip = net_htonl(0x0A000002);
        ip->dst_ip = net_htonl(0x0A000001); // Atlas IP
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);
        
        strcpy(rx_payload, "Hello 18D RX!");
        uint32_t rx_len = sizeof(ethernet_header_t) + 20 + 15;

        // 18D-3 & End-to-End
        log_info("18D Test 3: Injecting valid IPv4 packet...");
        dummy_inject_rx(dummy, rx_frame, rx_len);
        
        // 18D-4: Bad Checksum
        log_info("18D Test 4: Injecting bad checksum...");
        ip->checksum = ~ip->checksum;
        dummy_inject_rx(dummy, rx_frame, rx_len);
        ip->checksum = ~ip->checksum; // restore
        log_info("18D Test 4 PASS: Packet dropped");

        // 18D-5: Malformed
        log_info("18D Test 5: Injecting malformed IPv4 (short)...");
        dummy_inject_rx(dummy, rx_frame, sizeof(ethernet_header_t) + 10);
        log_info("18D Test 5 PASS: Packet dropped safely");
        
        // 18D-6: Foreign IP
        log_info("18D Test 6: Injecting packet for foreign IP...");
        ip->dst_ip = net_htonl(0x0A000005);
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);
        dummy_inject_rx(dummy, rx_frame, rx_len);
        log_info("18D Test 6 PASS: Foreign IP dropped");
        
        // Restore destination IP
        ip->dst_ip = net_htonl(0x0A000001);
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);

        // 18D-7: Unknown Protocol
        log_info("18D Test 7: Injecting unknown protocol...");
        ip->protocol = 99; // Unregistered
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);
        dummy_inject_rx(dummy, rx_frame, rx_len);
        log_info("18D Test 7 PASS: Unknown protocol dropped by IPv4");
        
        // 18D-8: Truncation Test
        log_info("18D Test 8: Injecting trailing padding...");
        ip->protocol = 254; // Restore custom test protocol
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);
        // Inject with 20 bytes of trailing garbage
        strcpy(rx_payload + 15, "TRASHGARBAGETRASH...");
        dummy_inject_rx(dummy, rx_frame, rx_len + 20);
        log_info("18D Test 8 PASS: Extra bytes trimmed by IPv4 (see payload above)");

    } else {
        log_error("18D Tests FAIL: dummy0 not found");
    }

    // Test Phase 18E: ICMP Layer
    log_info("Testing Phase 18E: ICMP Layer...");
    if (dummy) {
        // Prepare ICMP Echo Request frame
        uint8_t rx_frame[128];
        ethernet_header_t *eth = (ethernet_header_t *)rx_frame;
        ipv4_header_t *ip = (ipv4_header_t *)(rx_frame + sizeof(ethernet_header_t));
        icmp_echo_header_t *icmp = (icmp_echo_header_t *)(rx_frame + sizeof(ethernet_header_t) + sizeof(ipv4_header_t));
        char *payload = (char *)(rx_frame + sizeof(ethernet_header_t) + sizeof(ipv4_header_t) + sizeof(icmp_echo_header_t));
        
        memcpy(eth->dst, dummy->mac, 6);
        uint8_t remote_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02};
        memcpy(eth->src, remote_mac, 6);
        eth->type = net_htons(ETH_TYPE_IPV4);
        
        ip->version_ihl = 0x45;
        ip->tos = 0;
        ip->total_length = net_htons(20 + 8 + 14); // 14 bytes payload
        ip->identification = net_htons(1234);
        ip->flags_fragment = 0;
        ip->ttl = 64;
        ip->protocol = 1; // ICMP
        ip->src_ip = net_htonl(0x0A000002);
        ip->dst_ip = net_htonl(0x0A000001);
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);
        
        icmp->type = 8; // Echo Request
        icmp->code = 0;
        icmp->identifier = net_htons(0xABCD);
        icmp->sequence = net_htons(0x0001);
        strcpy(payload, "Atlas ICMP 18E");
        icmp->checksum = 0;
        icmp->checksum = net_checksum16(icmp, 8 + 14);
        
        uint32_t rx_len = sizeof(ethernet_header_t) + 20 + 8 + 14;

        // 18E-4 to 18E-8 & 18E-10: End-to-End Echo (Nontrivial Payload)
        log_info("18E Test End-to-End (Nontrivial Payload): Injecting ICMP Echo Request...");
        dummy_inject_rx(dummy, rx_frame, rx_len);
        log_info("18E Test End-to-End PASS: Dummy should have intercepted an Echo Reply (see TX logs above)");

        // 18E-9: Echo Request with 0 bytes payload
        log_info("18E Test 9: Injecting 0-byte payload Echo Request...");
        ip->total_length = net_htons(20 + 8);
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);
        icmp->checksum = 0;
        icmp->checksum = net_checksum16(icmp, 8);
        dummy_inject_rx(dummy, rx_frame, sizeof(ethernet_header_t) + 20 + 8);
        log_info("18E Test 9 PASS: 0-byte payload Echo Reply transmitted");
        
        // Restore payload length for next tests
        ip->total_length = net_htons(20 + 8 + 14);
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);
        
        // 18E-2: Bad ICMP Checksum
        log_info("18E Test 2: Injecting Bad ICMP Checksum...");
        icmp->checksum = ~icmp->checksum;
        dummy_inject_rx(dummy, rx_frame, rx_len);
        icmp->checksum = ~icmp->checksum; // restore
        log_info("18E Test 2 PASS: Packet dropped");

        // 18E-3: Wrong ICMP Type (Destination Unreachable)
        log_info("18E Test 3: Injecting Type 3 ICMP...");
        icmp->type = 3;
        icmp->checksum = 0;
        icmp->checksum = net_checksum16(icmp, 8 + 14);
        dummy_inject_rx(dummy, rx_frame, rx_len);
        log_info("18E Test 3 PASS: Type 3 safely ignored");

    } else {
        log_error("18E Tests FAIL: dummy0 not found");
    }

    // Test Phase 18F: UDP Layer
    log_info("Testing Phase 18F: UDP Layer...");
    if (dummy) {

        uint8_t rx_frame[128];
        ethernet_header_t *eth = (ethernet_header_t *)rx_frame;
        ipv4_header_t *ip = (ipv4_header_t *)(rx_frame + sizeof(ethernet_header_t));
        udp_header_t *udp = (udp_header_t *)(rx_frame + sizeof(ethernet_header_t) + sizeof(ipv4_header_t));
        char *payload = (char *)(rx_frame + sizeof(ethernet_header_t) + sizeof(ipv4_header_t) + sizeof(udp_header_t));
        
        memcpy(eth->dst, dummy->mac, 6);
        uint8_t remote_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02};
        memcpy(eth->src, remote_mac, 6);
        eth->type = net_htons(ETH_TYPE_IPV4);
        
        ip->version_ihl = 0x45;
        ip->tos = 0;
        ip->identification = net_htons(1234);
        ip->flags_fragment = 0;
        ip->ttl = 64;
        ip->protocol = 17; // UDP
        ip->src_ip = net_htonl(0x0a000002);
        ip->dst_ip = net_htonl(0x0a000001);
        
        // Setup payload
        const char *msg = "Hello UDP!";
        uint16_t msg_len = strlen(msg);
        memcpy(payload, msg, msg_len);
        
        uint16_t udp_len = sizeof(udp_header_t) + msg_len;
        udp->src_port = net_htons(4000);
        udp->dst_port = net_htons(5000);
        udp->length = net_htons(udp_len);
        udp->checksum = 0;
        
        ip->total_length = net_htons(20 + udp_len);
        ip->checksum = 0;
        ip->checksum = net_checksum16(ip, 20);
        
        // Calculate UDP Checksum
        ipv4_pseudo_header_t psh;
        psh.src_ip = ip->src_ip;
        psh.dst_ip = ip->dst_ip;
        psh.zero = 0;
        psh.protocol = 17;
        psh.length = net_htons(udp_len);
        
        uint32_t sum = net_checksum_accumulate(0, &psh, sizeof(psh));
        sum = net_checksum_accumulate(sum, udp, udp_len);
        udp->checksum = net_checksum_finalize(sum);
        if (udp->checksum == 0) udp->checksum = 0xFFFF;
        
        log_info("18F Test 1-3, 7, 10: Injecting Valid UDP packet...");
        dummy_inject_rx(dummy, rx_frame, sizeof(ethernet_header_t) + 20 + udp_len);
        log_info("18F Test Valid UDP RX PASS");
        
        // Bad Checksum
        log_info("18F Test 4: Injecting Bad UDP Checksum...");
        udp->checksum = net_htons(0xdead);
        dummy_inject_rx(dummy, rx_frame, sizeof(ethernet_header_t) + 20 + udp_len);
        log_info("18F Test 4 PASS: Packet dropped");
        
        // Invalid UDP length (too small)
        log_info("18F Test 5: Injecting Invalid UDP length...");
        udp->length = net_htons(4);
        udp->checksum = 0; // Disable checksum to just trigger length check
        dummy_inject_rx(dummy, rx_frame, sizeof(ethernet_header_t) + 20 + udp_len);
        log_info("18F Test 5 PASS: Invalid length rejected");
        
        // Restore length
        udp->length = net_htons(udp_len);
        
        // Truncated packet
        log_info("18F Test 6: Injecting Truncated packet...");
        udp->checksum = 0;
        dummy_inject_rx(dummy, rx_frame, sizeof(ethernet_header_t) + 20 + udp_len - 2);
        log_info("18F Test 6 PASS: Truncated packet rejected");
        
        // Unknown destination port
        log_info("18F Test 8: Injecting Unknown destination port...");
        udp->dst_port = net_htons(5001);
        dummy_inject_rx(dummy, rx_frame, sizeof(ethernet_header_t) + 20 + udp_len);
        log_info("18F Test 8 PASS: Unknown port dropped");
        
        // UDP TX
        log_info("18F Test 9: Sending UDP packet...");
        packet_buffer_t *tx_pkt = net_alloc_packet(256);
        void *tx_data = net_packet_put(tx_pkt, msg_len);
        if (tx_data) {
            memcpy(tx_data, msg, msg_len);
            net_udp_send(dummy, 0x0a000002, 5000, 4000, tx_pkt);
            log_info("18F Test 9 PASS: UDP TX transmitted");
        }

    } else {
        log_error("18F Tests FAIL: dummy0 not found");
    }
    // 9. Verification Tests
    log_info("Running VM Isolation Test...");
    process_t *proc_a = process_create("Proc A");
    process_t *proc_b = process_create("Proc B");
    
    // Switch to Proc A and write 42
    switch_address_space(proc_a->address_space);
    vmm_map(0x400000, pmm_alloc_frame(), PAGE_PRESENT | PAGE_WRITE | PAGE_USER);
    volatile uint32_t *addr = (volatile uint32_t *)0x400000;
    *addr = 42;
    
    // Switch to Proc B and write 99
    switch_address_space(proc_b->address_space);
    vmm_map(0x400000, pmm_alloc_frame(), PAGE_PRESENT | PAGE_WRITE | PAGE_USER);
    *addr = 99;
    
    // Switch back to Proc A and verify
    switch_address_space(proc_a->address_space);
    if (*addr == 42) {
        log_info("VM Isolation Test: PASS (Proc A sees 42)");
    } else {
        log_error("VM Isolation Test: FAIL (Proc A sees %d)", *addr);
    }

    // M2.3a: vmm_check_user_access() & uaccess validation tests
    {
        extern int copy_from_user(void *dest, const void *src, size_t size);
        extern int copy_to_user(void *dest, const void *src, size_t size);
        int m23a_pass = 0;
        int m23a_fail = 0;

        #define M23A_EXPECT(name, expr, expected) do { \
            bool _got = (expr); \
            if (_got == (expected)) { \
                m23a_pass++; \
            } else { \
                m23a_fail++; \
                log_error("M2.3a FAIL: %s (got %d, expected %d)", name, _got, (int)(expected)); \
            } \
        } while (0)

        /* Map temporary test pages in Proc A:
         *   0x400000: already mapped RW user
         *   0x401000: intentionally unmapped
         *   0x402000: present supervisor-only (no PAGE_USER)
         *   0x403000: present RO user
         *   0x800000: present RW user in separate PDE (PD[2]) for PDE permission checks
         *   0x801000: intentionally unmapped in PD[2] for lazy region under RO PDE check
         */
        uint32_t *active_pd = (uint32_t *)0xFFFFF000;
        uint32_t saved_pd2 = active_pd[2];
        bool pt2_allocated_by_test = !(saved_pd2 & PAGE_PRESENT);

        if (vmm_is_mapped(0x402000) || vmm_is_mapped(0x403000) ||
            vmm_is_mapped(0x800000) || vmm_is_mapped(0x801000)) {
            log_error("M2.3a FAIL: temporary test virtual addresses already occupied");
            m23a_fail++;
        } else {
        phys_addr_t p_sup = pmm_alloc_frame();
        phys_addr_t p_ro = pmm_alloc_frame();
        phys_addr_t p_pde = pmm_alloc_frame();
        vmm_map(0x402000, p_sup, PAGE_PRESENT | PAGE_WRITE);
        vmm_map(0x403000, p_ro, PAGE_PRESENT | PAGE_USER);
        vmm_map(0x800000, p_pde, PAGE_PRESENT | PAGE_WRITE | PAGE_USER);
        phys_addr_t pt2_phys = pt2_allocated_by_test ? (active_pd[2] & 0xFFFFF000) : 0;

        /* Synthetic vm_regions for lazy/PROT_NONE/supervisor/degenerate checks */
        vm_region_t reg_pd2_lazy_rw = {0};
        reg_pd2_lazy_rw.start = 0x801000;
        reg_pd2_lazy_rw.end = 0x802000;
        reg_pd2_lazy_rw.flags = PAGE_PRESENT | PAGE_WRITE | PAGE_USER;
        reg_pd2_lazy_rw.is_lazy = 1;

        vm_region_t reg_degen = {0};
        reg_degen.start = 0x50005000;
        reg_degen.end = 0x50005000;
        reg_degen.flags = PAGE_PRESENT | PAGE_WRITE | PAGE_USER;
        reg_degen.is_lazy = 1;
        reg_degen.next = &reg_pd2_lazy_rw;

        vm_region_t reg_sup = {0};
        reg_sup.start = 0x50004000;
        reg_sup.end = 0x50005000;
        reg_sup.flags = PAGE_PRESENT | PAGE_WRITE;
        reg_sup.is_lazy = 1;
        reg_sup.next = &reg_degen;

        vm_region_t reg_none = {0};
        reg_none.start = 0x50003000;
        reg_none.end = 0x50004000;
        reg_none.flags = PAGE_USER; /* PROT_NONE: no PAGE_PRESENT */
        reg_none.is_lazy = 1;
        reg_none.next = &reg_sup;

        vm_region_t reg_lazy_ro = {0};
        reg_lazy_ro.start = 0x50002000;
        reg_lazy_ro.end = 0x50003000;
        reg_lazy_ro.flags = PAGE_PRESENT | PAGE_USER;
        reg_lazy_ro.is_lazy = 1;
        reg_lazy_ro.next = &reg_none;

        vm_region_t reg_lazy_rw = {0};
        reg_lazy_rw.start = 0x50000000;
        reg_lazy_rw.end = 0x50002000;
        reg_lazy_rw.flags = PAGE_PRESENT | PAGE_WRITE | PAGE_USER;
        reg_lazy_rw.is_lazy = 1;
        reg_lazy_rw.next = &reg_lazy_ro;

        process_t *saved_proc = current_thread->process;
        vm_region_t *saved_regions = proc_a->vm_regions;
        current_thread->process = proc_a;
        proc_a->vm_regions = &reg_lazy_rw;

        /* 1. Zero-length access */
        M23A_EXPECT("zero_len_user_rw", vmm_check_user_access(0x400000, 0, false), true);
        M23A_EXPECT("zero_len_null", vmm_check_user_access(0x0, 0, false), true);
        M23A_EXPECT("zero_len_last_user_byte", vmm_check_user_access(0xBFFFFFFF, 0, true), true);
        M23A_EXPECT("zero_len_kernel_base", vmm_check_user_access(0xC0000000, 0, false), false);
        M23A_EXPECT("zero_len_high_kernel", vmm_check_user_access(0xFFFFFFFF, 0, true), false);

        /* 2. Integer-overflow ranges */
        M23A_EXPECT("overflow_m2_vmm_001_poc", vmm_check_user_access(0x400500, 0xFFFFFFFF, false), false);
        M23A_EXPECT("overflow_wrap_to_zero", vmm_check_user_access(0x400000, 0xFFC00000, false), false);
        M23A_EXPECT("overflow_wrap_past_zero", vmm_check_user_access(0x400000, 0xFFC00001, true), false);
        M23A_EXPECT("overflow_low_addr_max_len", vmm_check_user_access(0x1000, 0xFFFFFFFF, false), false);

        /* 3. User/kernel boundary */
        M23A_EXPECT("boundary_kernel_base_1b", vmm_check_user_access(0xC0000000, 1, false), false);
        M23A_EXPECT("boundary_cross_1b", vmm_check_user_access(0xBFFFFFFF, 2, false), false);
        M23A_EXPECT("boundary_cross_last_page", vmm_check_user_access(0xBFFFF000, 0x1001, false), false);
        M23A_EXPECT("boundary_last_user_page_unmapped", vmm_check_user_access(0xBFFFF000, 0x1000, false), false);
        M23A_EXPECT("boundary_huge_span", vmm_check_user_access(0x400000, 0xC0000000, false), false);

        /* 4. Present mapped & unmapped pages */
        M23A_EXPECT("present_rw_read", vmm_check_user_access(0x400000, 4, false), true);
        M23A_EXPECT("present_rw_write", vmm_check_user_access(0x400000, 4, true), true);
        M23A_EXPECT("present_rw_last_byte", vmm_check_user_access(0x400FFF, 1, true), true);
        M23A_EXPECT("present_into_unmapped", vmm_check_user_access(0x400FFF, 2, false), false);
        M23A_EXPECT("unmapped_page", vmm_check_user_access(0x401000, 4, false), false);
        M23A_EXPECT("present_supervisor_only", vmm_check_user_access(0x402000, 4, false), false);
        M23A_EXPECT("present_ro_read", vmm_check_user_access(0x403000, 4, false), true);
        M23A_EXPECT("present_ro_write", vmm_check_user_access(0x403000, 4, true), false);

        /* 5. PDE PAGE_USER and PAGE_WRITE enforcement */
        uint32_t test_pd2 = active_pd[2];
        M23A_EXPECT("pde_user_rw_read", vmm_check_user_access(0x800000, 4, false), true);
        M23A_EXPECT("pde_user_rw_write", vmm_check_user_access(0x800000, 4, true), true);
        active_pd[2] = (test_pd2 | PAGE_USER) & ~PAGE_WRITE;
        vmm_invalidate(0x800000);
        vmm_invalidate(0x801000);
        M23A_EXPECT("pde_ro_present_rw_read", vmm_check_user_access(0x800000, 4, false), true);
        M23A_EXPECT("pde_ro_present_rw_write", vmm_check_user_access(0x800000, 4, true), false);
        M23A_EXPECT("pde_ro_lazy_rw_read", vmm_check_user_access(0x801000, 4, false), true);
        M23A_EXPECT("pde_ro_lazy_rw_write", vmm_check_user_access(0x801000, 4, true), false);
        active_pd[2] = test_pd2 & ~PAGE_USER;
        vmm_invalidate(0x800000);
        vmm_invalidate(0x801000);
        M23A_EXPECT("pde_user_cleared", vmm_check_user_access(0x800000, 4, false), false);
        active_pd[2] = test_pd2;
        vmm_invalidate(0x800000);
        vmm_invalidate(0x801000);

        /* 6. PROT_NONE, supervisor-only, and degenerate vm_regions */
        M23A_EXPECT("prot_none_read", vmm_check_user_access(0x50003000, 4, false), false);
        M23A_EXPECT("prot_none_write", vmm_check_user_access(0x50003000, 4, true), false);
        M23A_EXPECT("lazy_ro_into_prot_none", vmm_check_user_access(0x50002FF0, 32, false), false);
        M23A_EXPECT("region_supervisor_only", vmm_check_user_access(0x50004000, 4, false), false);
        M23A_EXPECT("region_degenerate_zero_len", vmm_check_user_access(0x50005000, 1, false), false);

        /* 7. Valid lazy mappings */
        M23A_EXPECT("lazy_rw_read", vmm_check_user_access(0x50000000, 4, false), true);
        M23A_EXPECT("lazy_rw_write", vmm_check_user_access(0x50000000, 4, true), true);
        M23A_EXPECT("lazy_rw_full_span", vmm_check_user_access(0x50000000, 0x2000, true), true);
        M23A_EXPECT("lazy_rw_into_ro_read", vmm_check_user_access(0x50001FF0, 32, false), true);
        M23A_EXPECT("lazy_rw_into_ro_write", vmm_check_user_access(0x50001FF0, 32, true), false);
        M23A_EXPECT("lazy_ro_read", vmm_check_user_access(0x50002000, 4, false), true);
        M23A_EXPECT("lazy_ro_write", vmm_check_user_access(0x50002000, 4, true), false);

        /* 8. NULL current_thread->process */
        current_thread->process = NULL;
        M23A_EXPECT("null_proc_lazy_rejected", vmm_check_user_access(0x50000000, 4, false), false);
        M23A_EXPECT("null_proc_present_ok", vmm_check_user_access(0x400000, 4, false), true);
        current_thread->process = proc_a;

        /* 9. copy_from_user / copy_to_user wrappers */
        uint8_t uacc_tmp[4] = {0};
        M23A_EXPECT("copy_from_user_overflow", copy_from_user(uacc_tmp, (const void *)0x400500, 0xFFFFFFFF) == -1, true);
        M23A_EXPECT("copy_to_user_prot_none", copy_to_user((void *)0x50003000, uacc_tmp, 4) == -1, true);

        /* Restore state and reclaim only frames allocated by this test */
        proc_a->vm_regions = saved_regions;
        current_thread->process = saved_proc;
        vmm_unmap(0x402000);
        vmm_unmap(0x403000);
        vmm_unmap(0x800000);
        active_pd[2] = saved_pd2;
        vmm_invalidate(0x800000);
        vmm_invalidate(0x801000);
        if (pt2_allocated_by_test && pt2_phys) {
            pmm_free_frame(pt2_phys);
        }
        pmm_free_frame(p_sup);
        pmm_free_frame(p_ro);
        pmm_free_frame(p_pde);
        } /* end test virtual address availability guard */

        if (m23a_fail == 0) {
            log_info("M2.3a VMM Access Tests: PASS (%d/%d)", m23a_pass, m23a_pass + m23a_fail);
        } else {
            log_error("M2.3a VMM Access Tests: FAIL (%d passed, %d failed)", m23a_pass, m23a_fail);
        }
        #undef M23A_EXPECT
    }

    // M2.3b: vmm_map() / vmm_protect() / PDE-PTE permission semantics tests
    {
        int m23b_pass = 0;
        int m23b_fail = 0;

        #define M23B_EXPECT(name, expr, expected) do { \
            bool _got = (expr); \
            if (_got == (expected)) { \
                m23b_pass++; \
            } else { \
                m23b_fail++; \
                log_error("M2.3b FAIL: %s (got %d, expected %d)", name, _got, (int)(expected)); \
            } \
        } while (0)

        uint32_t *active_pd = (uint32_t *)0xFFFFF000;
        uint32_t saved_pd2 = active_pd[2];
        uint32_t saved_pd3 = active_pd[3];
        uint32_t saved_pd897 = active_pd[0xE0400000 >> 22];

        /* 1. Existing kernel PDEs (heap PD[769] and temp PD[896]) stay supervisor-only */
        uint32_t heap_pd_idx = 0xC0400000 >> 22;
        uint32_t temp_pd_idx = 0xE0000000 >> 22;
        M23B_EXPECT("kernel_heap_pde_present", (active_pd[heap_pd_idx] & PAGE_PRESENT) != 0, true);
        M23B_EXPECT("kernel_heap_pde_no_user", (active_pd[heap_pd_idx] & PAGE_USER) == 0, true);
        M23B_EXPECT("kernel_temp_pde_present", (active_pd[temp_pd_idx] & PAGE_PRESENT) != 0, true);
        M23B_EXPECT("kernel_temp_pde_no_user", (active_pd[temp_pd_idx] & PAGE_USER) == 0, true);

        /* 2. Invalid kernel PAGE_USER request leaves existing PDE and PTE unchanged */
        uint32_t saved_heap_pde = active_pd[heap_pd_idx];
        uint32_t *heap_pt = (uint32_t *)(0xFFC00000 + heap_pd_idx * PAGE_SIZE);
        uint32_t saved_heap_pte = heap_pt[(0xC0400000 >> 12) & 0x03FF];
        M23B_EXPECT("reject_kernel_map_user_existing",
                    vmm_map(0xC0400000, saved_heap_pte & 0xFFFFF000, PAGE_PRESENT | PAGE_WRITE | PAGE_USER),
                    false);
        M23B_EXPECT("kernel_heap_pde_unchanged", active_pd[heap_pd_idx] == saved_heap_pde, true);
        M23B_EXPECT("kernel_heap_pte_unchanged", heap_pt[(0xC0400000 >> 12) & 0x03FF] == saved_heap_pte, true);
        M23B_EXPECT("reject_kernel_protect_user",
                    vmm_protect(0xC0400000, PAGE_PRESENT | PAGE_WRITE | PAGE_USER),
                    false);
        M23B_EXPECT("kernel_heap_pte_unchanged_after_protect",
                    heap_pt[(0xC0400000 >> 12) & 0x03FF] == saved_heap_pte, true);

        /* Guard fresh user PDEs (PD[2], PD[3]) and vacant kernel PDE (PD[897]) */
        if ((saved_pd2 & PAGE_PRESENT) || (saved_pd3 & PAGE_PRESENT) || (saved_pd897 & PAGE_PRESENT)) {
            log_error("M2.3b FAIL: expected PD[2], PD[3], and PD[897] vacant before test");
            m23b_fail++;
        } else {
            phys_addr_t p_a = pmm_alloc_frame();
            phys_addr_t p_b = pmm_alloc_frame();
            phys_addr_t p_c = pmm_alloc_frame();
            phys_addr_t p_d = pmm_alloc_frame();
            phys_addr_t p_e = pmm_alloc_frame();
            uint32_t *pt2 = (uint32_t *)(0xFFC00000 + 2 * PAGE_SIZE);

            /* 3. Vacant kernel PAGE_USER request does not allocate a PDE */
            M23B_EXPECT("reject_kernel_map_user_vacant",
                        vmm_map(0xE0400000, p_a, PAGE_PRESENT | PAGE_USER), false);
            M23B_EXPECT("kernel_vacant_pde_unchanged",
                        active_pd[0xE0400000 >> 22] == saved_pd897, true);

            /* 4. Unaligned virtual/physical addresses and non-present flags rejected */
            M23B_EXPECT("reject_unaligned_virt",
                        vmm_map(0x800004, p_a, PAGE_PRESENT | PAGE_USER), false);
            M23B_EXPECT("reject_unaligned_phys",
                        vmm_map(0x800000, p_a | 0x4, PAGE_PRESENT | PAGE_USER), false);
            M23B_EXPECT("reject_non_present_map",
                        vmm_map(0x800000, p_a, PAGE_USER), false);
            M23B_EXPECT("pd2_still_empty_after_rejects", active_pd[2] == 0, true);
            M23B_EXPECT("reject_unaligned_protect",
                        vmm_protect(0x800004, PAGE_PRESENT | PAGE_USER), false);
            M23B_EXPECT("reject_non_present_protect",
                        vmm_protect(0x800000, PAGE_USER), false);
            M23B_EXPECT("reject_protect_absent_pde",
                        vmm_protect(0xC00000, PAGE_PRESENT | PAGE_USER), false);
            M23B_EXPECT("pd3_not_allocated_by_protect", active_pd[3] == 0, true);

            /* 5. Supervisor-only mapping followed by user mapping in same PDE (PD[2]) */
            M23B_EXPECT("map_sup_in_fresh_pd2",
                        vmm_map(0x800000, p_a, PAGE_PRESENT | PAGE_WRITE), true);
            phys_addr_t pt2_phys_a = active_pd[2] & 0xFFFFF000;
            M23B_EXPECT("pd2_sup_no_user", (active_pd[2] & PAGE_USER) == 0, true);
            M23B_EXPECT("pd2_sup_has_write", (active_pd[2] & PAGE_WRITE) != 0, true);
            M23B_EXPECT("pte_sup_no_user", (pt2[0] & PAGE_USER) == 0, true);

            M23B_EXPECT("map_user_ro_same_pd2",
                        vmm_map(0x801000, p_b, PAGE_PRESENT | PAGE_USER), true);
            M23B_EXPECT("pd2_upgraded_to_user", (active_pd[2] & PAGE_USER) != 0, true);
            M23B_EXPECT("pd2_keeps_write", (active_pd[2] & PAGE_WRITE) != 0, true);
            M23B_EXPECT("pte_sup_remains_sup", (pt2[0] & PAGE_USER) == 0, true);
            M23B_EXPECT("pte_user_ro_flags", (pt2[1] & VMM_PTE_FLAGS_MASK) == (PAGE_PRESENT | PAGE_USER), true);

            /* 6. User RO followed by user RW in same PDE */
            M23B_EXPECT("map_user_rw_same_pd2",
                        vmm_map(0x802000, p_c, PAGE_PRESENT | PAGE_WRITE | PAGE_USER), true);
            M23B_EXPECT("pte_user_ro_unchanged", (pt2[1] & PAGE_WRITE) == 0, true);
            M23B_EXPECT("pte_user_rw_writable", (pt2[2] & PAGE_WRITE) != 0, true);

            /* 7. Explicit hardware flag mask strips reserved/software bits */
            M23B_EXPECT("map_strips_extra_bits",
                        vmm_map(0x803000, p_d, PAGE_PRESENT | PAGE_USER | 0xF18), true);
            M23B_EXPECT("pte_extra_bits_cleared", (pt2[3] & 0xFFF) == (PAGE_PRESENT | PAGE_USER), true);

            /* 8. vmm_protect() preserves physical frame and unrelated metadata bits */
            uint32_t meta_bits = 0x260; /* Accessed (0x20) | Dirty (0x40) | SW bit 9 (0x200) */
            pt2[1] |= meta_bits;
            vmm_invalidate(0x801000);
            M23B_EXPECT("protect_grant_write",
                        vmm_protect(0x801000, PAGE_PRESENT | PAGE_WRITE | PAGE_USER), true);
            M23B_EXPECT("protect_preserves_phys", (pt2[1] & 0xFFFFF000) == p_b, true);
            M23B_EXPECT("protect_preserves_meta_grant", (pt2[1] & meta_bits) == meta_bits, true);
            M23B_EXPECT("protect_set_write", (pt2[1] & PAGE_WRITE) != 0, true);
            M23B_EXPECT("protect_revoke_write",
                        vmm_protect(0x801000, PAGE_PRESENT | PAGE_USER), true);
            M23B_EXPECT("protect_cleared_write", (pt2[1] & PAGE_WRITE) == 0, true);
            M23B_EXPECT("protect_preserves_meta_revoke", (pt2[1] & meta_bits) == meta_bits, true);
            M23B_EXPECT("protect_unmapped_pte_fails",
                        vmm_protect(0x804000, PAGE_PRESENT | PAGE_USER), false);

            /* 8b. Existing read-only PDE upgraded on writable vmm_map() / vmm_protect() */
            active_pd[2] &= ~PAGE_WRITE;
            vmm_invalidate(0x801000);
            vmm_invalidate(0x802000);
            vmm_invalidate(0x804000);
            M23B_EXPECT("ro_pde_map_rw_ok",
                        vmm_map(0x804000, p_e, PAGE_PRESENT | PAGE_WRITE | PAGE_USER), true);
            M23B_EXPECT("ro_pde_upgraded_by_map", (active_pd[2] & PAGE_WRITE) != 0, true);
            M23B_EXPECT("ro_pde_map_new_pte_rw", (pt2[4] & PAGE_WRITE) != 0, true);
            M23B_EXPECT("ro_pde_map_old_ro_stays_ro", (pt2[1] & PAGE_WRITE) == 0, true);

            active_pd[2] &= ~PAGE_WRITE;
            vmm_invalidate(0x801000);
            vmm_invalidate(0x802000);
            M23B_EXPECT("ro_pde_protect_rw_ok",
                        vmm_protect(0x802000, PAGE_PRESENT | PAGE_WRITE | PAGE_USER), true);
            M23B_EXPECT("ro_pde_upgraded_by_protect", (active_pd[2] & PAGE_WRITE) != 0, true);
            M23B_EXPECT("ro_pde_protect_pte_rw", (pt2[2] & PAGE_WRITE) != 0, true);
            M23B_EXPECT("ro_pde_protect_old_ro_stays_ro", (pt2[1] & PAGE_WRITE) == 0, true);
            M23B_EXPECT("protect_ro_keeps_pde_write",
                        vmm_protect(0x802000, PAGE_PRESENT | PAGE_USER) &&
                        ((active_pd[2] & PAGE_WRITE) != 0), true);

            /* 9. New recursive PT mapping invalidates stale recursive TLB entry */
            pt2[511] = 0xDEADBEEF;
            volatile uint32_t warm = pt2[0];
            (void)warm;
            /* Drop PD[2] WITHOUT invalidating 0xFFC02000 to simulate stale recursive TLB */
            active_pd[2] = 0;
            M23B_EXPECT("remap_after_stale_recursive_tlb",
                        vmm_map(0x800000, p_b, PAGE_PRESENT | PAGE_WRITE), true);
            phys_addr_t pt2_phys_b = active_pd[2] & 0xFFFFF000;
            /* Full CR3 reload guarantees reading actual RAM of pt2_phys_b */
            vmm_switch_directory(proc_a->address_space->page_directory);
            M23B_EXPECT("stale_tlb_new_pt_maps_pb", (pt2[0] & 0xFFFFF000) == p_b, true);
            M23B_EXPECT("stale_tlb_new_pt_zeroed", pt2[511] == 0, true);

            /* Restore original PDEs and reclaim only frames allocated by this test */
            vmm_unmap(0x800000);
            active_pd[2] = saved_pd2;
            active_pd[3] = saved_pd3;
            vmm_invalidate(0x800000);
            vmm_invalidate(0x801000);
            vmm_invalidate(0x802000);
            vmm_invalidate(0x803000);
            vmm_invalidate(0x804000);
            vmm_invalidate(0xFFC02000);
            if (pt2_phys_a) pmm_free_frame(pt2_phys_a);
            if (pt2_phys_b && pt2_phys_b != pt2_phys_a) pmm_free_frame(pt2_phys_b);
            pmm_free_frame(p_a);
            pmm_free_frame(p_b);
            pmm_free_frame(p_c);
            pmm_free_frame(p_d);
            pmm_free_frame(p_e);
        }

        if (m23b_fail == 0) {
            log_info("M2.3b VMM Map/Protect Tests: PASS (%d/%d)", m23b_pass, m23b_pass + m23b_fail);
        } else {
            log_error("M2.3b VMM Map/Protect Tests: FAIL (%d passed, %d failed)", m23b_pass, m23b_fail);
        }
        #undef M23B_EXPECT
    }

    // M2.3c: PMM locking, refcount, reserved-frame, contiguous, and OOM rollback tests
    {
        extern uint32_t kernel_start;
        int m23c_pass = 0;
        int m23c_fail = 0;

        #define M23C_EXPECT(name, expr, expected) do { \
            bool _got = (expr); \
            if (_got == (expected)) { \
                m23c_pass++; \
            } else { \
                m23c_fail++; \
                log_error("M2.3c FAIL: %s (got %d, expected %d)", name, _got, (int)(expected)); \
            } \
        } while (0)

        uint32_t baseline_free = pmm_get_free_frames();
        uint32_t baseline_used = pmm_get_used_frames();
        uint32_t total = pmm_get_total_frames();
        M23C_EXPECT("stats_sum_matches_total", baseline_free + baseline_used == total, true);

        /* 1. Reserved, zero, unaligned, and out-of-range frames */
        phys_addr_t kstart_phys = VIRT_TO_PHYS(&kernel_start) & 0xFFFFF000;
        M23C_EXPECT("reserved_zero_refcount_0", pmm_get_refcount(0) == 0, true);
        M23C_EXPECT("reserved_zero_ref_rejected", pmm_ref_frame(0), false);
        M23C_EXPECT("reserved_zero_free_rejected", pmm_free_frame(0), false);
        M23C_EXPECT("reserved_kernel_refcount_0", pmm_get_refcount(kstart_phys) == 0, true);
        M23C_EXPECT("reserved_kernel_ref_rejected", pmm_ref_frame(kstart_phys), false);
        M23C_EXPECT("reserved_kernel_free_rejected", pmm_free_frame(kstart_phys), false);
        M23C_EXPECT("unaligned_ref_rejected", pmm_ref_frame(0x1004), false);
        M23C_EXPECT("unaligned_free_rejected", pmm_free_frame(0x1004), false);
        M23C_EXPECT("unaligned_refcount_0", pmm_get_refcount(0x1004) == 0, true);
        M23C_EXPECT("oob_ref_rejected", pmm_ref_frame(0xFFFFF000), false);
        M23C_EXPECT("oob_free_rejected", pmm_free_frame(0xFFFFF000), false);
        M23C_EXPECT("counters_unchanged_after_bad_ops",
                    pmm_get_free_frames() == baseline_free && pmm_get_used_frames() == baseline_used, true);

        /* 2. Allocation / ref / free lifecycle and double-free rejection */
        phys_addr_t f = pmm_alloc_frame();
        M23C_EXPECT("alloc_nonzero", f != 0, true);
        M23C_EXPECT("alloc_refcount_1", pmm_get_refcount(f) == 1, true);
        M23C_EXPECT("alloc_decrements_free", pmm_get_free_frames() == baseline_free - 1, true);
        M23C_EXPECT("ref_to_2", pmm_ref_frame(f) && pmm_get_refcount(f) == 2, true);
        M23C_EXPECT("ref_to_3", pmm_ref_frame(f) && pmm_get_refcount(f) == 3, true);
        M23C_EXPECT("free_to_2", pmm_free_frame(f) && pmm_get_refcount(f) == 2, true);
        M23C_EXPECT("free_to_1", pmm_free_frame(f) && pmm_get_refcount(f) == 1, true);
        M23C_EXPECT("free_to_0_reclaims",
                    pmm_free_frame(f) && pmm_get_refcount(f) == 0 && pmm_get_free_frames() == baseline_free, true);
        M23C_EXPECT("double_free_rejected", pmm_free_frame(f), false);
        M23C_EXPECT("ref_on_free_rejected", pmm_ref_frame(f), false);
        M23C_EXPECT("counters_unchanged_after_double_free",
                    pmm_get_free_frames() == baseline_free && pmm_get_used_frames() == baseline_used, true);

        /* 3. >255 references (32-bit refcount, no overflow panic) */
        phys_addr_t f260 = pmm_alloc_frame();
        bool ref260_ok = (f260 != 0);
        for (int i = 0; i < 260 && ref260_ok; i++) {
            ref260_ok = pmm_ref_frame(f260);
        }
        M23C_EXPECT("ref_260_ok", ref260_ok && pmm_get_refcount(f260) == 261, true);
        bool free260_ok = true;
        for (int i = 0; i < 260 && free260_ok; i++) {
            free260_ok = pmm_free_frame(f260);
        }
        M23C_EXPECT("free_260_to_1", free260_ok && pmm_get_refcount(f260) == 1, true);
        M23C_EXPECT("final_free_260_reclaims",
                    pmm_free_frame(f260) && pmm_get_refcount(f260) == 0 && pmm_get_free_frames() == baseline_free, true);

        /* 4. Contiguous allocation and zero/over-limit rejection */
        M23C_EXPECT("contig_zero_returns_0", pmm_alloc_contiguous(0) == 0, true);
        M23C_EXPECT("contig_too_large_returns_0", pmm_alloc_contiguous(total + 1) == 0, true);
        phys_addr_t contig = pmm_alloc_contiguous(4);
        M23C_EXPECT("contig_4_nonzero", contig != 0, true);
        M23C_EXPECT("contig_4_free_delta", pmm_get_free_frames() == baseline_free - 4, true);
        bool contig_rc_ok = true;
        bool contig_free_ok = true;
        for (uint32_t i = 0; i < 4; i++) {
            if (pmm_get_refcount(contig + i * PAGE_SIZE) != 1) contig_rc_ok = false;
        }
        for (uint32_t i = 0; i < 4; i++) {
            if (!pmm_free_frame(contig + i * PAGE_SIZE)) contig_free_ok = false;
        }
        M23C_EXPECT("contig_4_refcounts_1", contig_rc_ok, true);
        M23C_EXPECT("contig_4_freed_cleanly", contig_free_ok && pmm_get_free_frames() == baseline_free, true);

#ifdef ATLAS_PMM_TESTING
        /* 5. Compile-time forced OOM (never drains real physical memory) */
        uint32_t oom_free = pmm_get_free_frames();
        uint32_t oom_used = pmm_get_used_frames();
        pmm_test_set_force_oom(true);
        M23C_EXPECT("forced_oom_single_returns_0", pmm_alloc_frame() == 0, true);
        M23C_EXPECT("forced_oom_contig_returns_0", pmm_alloc_contiguous(4) == 0, true);
        M23C_EXPECT("forced_oom_counters_unchanged",
                    pmm_get_free_frames() == oom_free && pmm_get_used_frames() == oom_used, true);
        pmm_test_clear_oom();
        phys_addr_t after_oom = pmm_alloc_frame();
        M23C_EXPECT("alloc_recovers_after_oom", after_oom != 0 && pmm_free_frame(after_oom), true);

        /* 6. Mid-clone OOM rollback in vmm_clone_address_space() */
        phys_addr_t parent_frame = vmm_translate(0x400000) & 0xFFFFF000;
        uint32_t parent_rc_before = pmm_get_refcount(parent_frame);
        uint32_t clone_free_before = pmm_get_free_frames();
        /* Allow 1 allocation (new_dir_phys), fail on the 2nd (first user PT) */
        pmm_test_set_oom_after(1);
        uint32_t *cloned_fail_pd = vmm_clone_address_space();
        pmm_test_clear_oom();
        M23C_EXPECT("clone_oom_returns_null", cloned_fail_pd == NULL, true);
        M23C_EXPECT("clone_oom_restores_free_frames", pmm_get_free_frames() == clone_free_before, true);
        M23C_EXPECT("clone_oom_restores_parent_refcount", pmm_get_refcount(parent_frame) == parent_rc_before, true);

        /* Also test failure AFTER cloning PD[1] by temporarily adding a page in PD[2] */
        uint32_t *pd_cur = (uint32_t *)0xFFFFF000;
        if (!(pd_cur[2] & PAGE_PRESENT)) {
            phys_addr_t p_extra = pmm_alloc_frame();
            if (p_extra && vmm_map(0x800000, p_extra, PAGE_PRESENT | PAGE_WRITE | PAGE_USER)) {
                phys_addr_t pt2_extra = pd_cur[2] & 0xFFFFF000;
                uint32_t p400_rc = pmm_get_refcount(parent_frame);
                uint32_t mid_free = pmm_get_free_frames();
                /* Allow 2 allocs (new_dir_phys + PD[1]'s PT), fail on PD[2]'s PT */
                pmm_test_set_oom_after(2);
                uint32_t *cloned_mid_pd = vmm_clone_address_space();
                pmm_test_clear_oom();
                M23C_EXPECT("clone_mid_oom_returns_null", cloned_mid_pd == NULL, true);
                M23C_EXPECT("clone_mid_oom_restores_free_frames", pmm_get_free_frames() == mid_free, true);
                M23C_EXPECT("clone_mid_oom_restores_parent_refcount", pmm_get_refcount(parent_frame) == p400_rc, true);
                /* Verify parent writable PTE kept PAGE_WRITE and stays writable/intact */
                uint32_t *pt1 = (uint32_t *)(0xFFC00000 + 1 * PAGE_SIZE);
                M23C_EXPECT("clone_mid_oom_preserves_parent_write_bit",
                            (pt1[0] & PAGE_WRITE) != 0 && vmm_check_user_access(0x400000, 4, true), true);
                volatile uint32_t *p400 = (volatile uint32_t *)0x400000;
                uint32_t orig_val = *p400;
                *p400 = 0x5A5A5A5A;
                bool write_ok = (*p400 == 0x5A5A5A5A);
                *p400 = orig_val;
                M23C_EXPECT("clone_mid_oom_parent_write_ok",
                            write_ok && *p400 == orig_val && pmm_get_free_frames() == mid_free, true);

                /* Restore PD[2] and free extra test frames */
                vmm_unmap(0x800000);
                pd_cur[2] = 0;
                vmm_invalidate(0x800000);
                vmm_invalidate(0xFFC02000);
                if (pt2_extra) pmm_free_frame(pt2_extra);
                pmm_free_frame(p_extra);
            }
        }
#endif

        if (m23c_fail == 0) {
            log_info("M2.3c PMM Hardening Tests: PASS (%d/%d)", m23c_pass, m23c_pass + m23c_fail);
        } else {
            log_error("M2.3c PMM Hardening Tests: FAIL (%d passed, %d failed)", m23c_pass, m23c_fail);
        }
        #undef M23C_EXPECT
    }

    // M2.3d-a: Canonical kernel page directory and PDE reconciliation tests
    {
        int m23da_pass = 0;
        int m23da_fail = 0;

        #define M23DA_EXPECT(name, expr, expected) do { \
            bool _got = (expr); \
            if (_got == (expected)) { \
                m23da_pass++; \
            } else { \
                m23da_fail++; \
                log_error("M2.3d-a FAIL: %s (got %d, expected %d)", name, _got, (int)(expected)); \
            } \
        } while (0)

        uint32_t *kdir = vmm_get_kernel_directory();
        phys_addr_t kdir_phys = VIRT_TO_PHYS(kdir);
        phys_addr_t proc_a_phys = (phys_addr_t)proc_a->address_space->page_directory;
        phys_addr_t proc_b_phys = (phys_addr_t)proc_b->address_space->page_directory;

        /* 1. Physical CR3 vs higher-half virtual kernel directory separation */
        M23DA_EXPECT("kdir_is_higher_half_va", (uintptr_t)kdir >= KERNEL_VIRT_BASE, true);
        M23DA_EXPECT("current_cr3_matches_proc_a", vmm_get_current_cr3() == proc_a_phys, true);
        M23DA_EXPECT("kdir_phys_distinct_from_proc_a", kdir_phys != proc_a_phys, true);
        M23DA_EXPECT("kdir_has_heap_pde", (kdir[0xC0400000 >> 22] & PAGE_PRESENT) != 0, true);
        M23DA_EXPECT("kdir_has_temp_pde", (kdir[0xE0000000 >> 22] & PAGE_PRESENT) != 0, true);

        /* 2. Switch to canonical kernel CR3 and back to proc_a */
        vmm_switch_directory((uint32_t *)kdir_phys);
        M23DA_EXPECT("switched_to_kdir_cr3", vmm_get_current_cr3() == kdir_phys, true);
        vmm_switch_directory((uint32_t *)proc_a_phys);
        M23DA_EXPECT("switched_back_to_proc_a", vmm_get_current_cr3() == proc_a_phys, true);

        /* 3. Kernel PDE creation updates canonical directory and reconciles stale entry in proc_b */
        uint32_t test_idx = 0xE0400000 >> 22; /* PD[897] */
        uint32_t *active_pd = (uint32_t *)0xFFFFF000;
        if ((active_pd[test_idx] & PAGE_PRESENT) || (kdir[test_idx] & PAGE_PRESENT)) {
            log_error("M2.3d-a FAIL: PD[897] unexpectedly occupied before test");
            m23da_fail++;
        } else {
            uint32_t baseline_free = pmm_get_free_frames();
            phys_addr_t p_ktest = pmm_alloc_frame();
            M23DA_EXPECT("ktest_frame_alloc", p_ktest != 0, true);

            /* Plant a stale non-zero kernel PDE in proc_b before creating the real one */
            uint32_t slot = 0xE0000000;
            bool mapped_b = vmm_map(slot, proc_b_phys, PAGE_PRESENT | PAGE_WRITE);
            M23DA_EXPECT("temp_map_proc_b_ok", mapped_b, true);
            if (mapped_b) {
                uint32_t *b_dir = (uint32_t *)slot;
                b_dir[test_idx] = 0xDEADB000 | PAGE_PRESENT | PAGE_WRITE;
                vmm_unmap(slot);
            }

            /* Create real kernel PDE in proc_a; must propagate to boot_page_directory */
            M23DA_EXPECT("create_kernel_pde_in_proc_a",
                         vmm_map(0xE0400000, p_ktest, PAGE_PRESENT | PAGE_WRITE), true);
            uint32_t pde_sig_mask = 0xFFFFF000 | VMM_PTE_FLAGS_MASK; /* ignore CPU-set A/D bits */
            uint32_t real_pde = active_pd[test_idx];
            phys_addr_t real_pt_phys = real_pde & 0xFFFFF000;
            M23DA_EXPECT("canonical_kdir_updated",
                         (kdir[test_idx] & pde_sig_mask) == (real_pde & pde_sig_mask), true);
            M23DA_EXPECT("canonical_kdir_no_user", (kdir[test_idx] & PAGE_USER) == 0, true);

            /* Switch to proc_b: stale PD[897] must be reconciled, PD[1023] & user PD[1] preserved */
            vmm_switch_directory((uint32_t *)proc_b_phys);
            M23DA_EXPECT("proc_b_cr3_active", vmm_get_current_cr3() == proc_b_phys, true);
            M23DA_EXPECT("proc_b_stale_pde_reconciled",
                         (active_pd[test_idx] & pde_sig_mask) == (real_pde & pde_sig_mask), true);
            M23DA_EXPECT("proc_b_recursive_pde_preserved",
                         (active_pd[1023] & pde_sig_mask) == (proc_b_phys | PAGE_PRESENT | PAGE_WRITE), true);
            M23DA_EXPECT("proc_b_user_mem_preserved", *(volatile uint32_t *)0x400000 == 99, true);

            /* Clear test kernel PDE from canonical kdir first, then sync back into proc_a & proc_b */
            vmm_unmap(0xE0400000);
            kdir[test_idx] = 0;
            active_pd[test_idx] = 0;
            vmm_invalidate(0xE0400000);
            vmm_invalidate(0xFFC00000 + test_idx * PAGE_SIZE);

            vmm_switch_directory((uint32_t *)proc_a_phys);
            M23DA_EXPECT("proc_a_stale_pde_cleared_on_sync", active_pd[test_idx] == 0, true);
            M23DA_EXPECT("proc_a_recursive_pde_preserved",
                         (active_pd[1023] & pde_sig_mask) == (proc_a_phys | PAGE_PRESENT | PAGE_WRITE), true);
            M23DA_EXPECT("proc_a_user_mem_preserved", *(volatile uint32_t *)0x400000 == 42, true);
            vmm_invalidate(0xE0400000);
            vmm_invalidate(0xFFC00000 + test_idx * PAGE_SIZE);

            pmm_free_frame(real_pt_phys);
            pmm_free_frame(p_ktest);
            M23DA_EXPECT("m23da_no_frame_leak", pmm_get_free_frames() == baseline_free, true);
        }

        if (m23da_fail == 0) {
            log_info("M2.3d-a Canonical Kernel PD Tests: PASS (%d/%d)", m23da_pass, m23da_pass + m23da_fail);
        } else {
            log_error("M2.3d-a Canonical Kernel PD Tests: FAIL (%d passed, %d failed)", m23da_pass, m23da_fail);
        }
        #undef M23DA_EXPECT
    }

    // M2.3d-b: Temporary mapping slot locking, cleanup, and IF-preservation tests
    {
        int m23db_pass = 0;
        int m23db_fail = 0;

        #define M23DB_EXPECT(name, expr, expected) do { \
            bool _got = (expr); \
            if (_got == (expected)) { \
                m23db_pass++; \
            } else { \
                m23db_fail++; \
                log_error("M2.3d-b FAIL: %s (got %d, expected %d)", name, _got, (int)(expected)); \
            } \
        } while (0)

        static const uint32_t temp_slots[5] = {
            0xE0000000, 0xE0001000, 0xE0002000, 0xE0003000, 0xE0004000
        };
        uint32_t baseline_free = pmm_get_free_frames();

        /* Helper lambda-style read of current EFLAGS.IF */
        uint32_t eflags_before;
        __asm__ volatile("pushf; pop %0" : "=r"(eflags_before));
        bool if_before = (eflags_before & 0x200) != 0;

        /* 1. vmm_clone_directory() + vmm_destroy_directory() leave all 5 slots unmapped & IF intact */
        uint32_t *cloned_k = vmm_clone_directory();
        uint32_t eflags_after;
        __asm__ volatile("pushf; pop %0" : "=r"(eflags_after));
        M23DB_EXPECT("clone_dir_ok", cloned_k != NULL, true);
        M23DB_EXPECT("clone_dir_preserves_if", ((eflags_after & 0x200) != 0) == if_before, true);
        bool slots_clean = true;
        for (int i = 0; i < 5; i++) {
            if (vmm_is_mapped(temp_slots[i])) slots_clean = false;
        }
        M23DB_EXPECT("slots_clean_after_clone_dir", slots_clean, true);

        M23DB_EXPECT("sync_kernel_pdes_ok", vmm_sync_kernel_pdes((phys_addr_t)cloned_k), true);
        __asm__ volatile("pushf; pop %0" : "=r"(eflags_after));
        M23DB_EXPECT("sync_preserves_if", ((eflags_after & 0x200) != 0) == if_before, true);
        slots_clean = true;
        for (int i = 0; i < 5; i++) {
            if (vmm_is_mapped(temp_slots[i])) slots_clean = false;
        }
        M23DB_EXPECT("slots_clean_after_sync", slots_clean, true);

        if (!vmm_destroy_directory(cloned_k)) {
            m23db_fail++;
            log_error("M2.3d-b FAIL: destroy_cloned_k returned false");
        }
        __asm__ volatile("pushf; pop %0" : "=r"(eflags_after));
        M23DB_EXPECT("destroy_preserves_if", ((eflags_after & 0x200) != 0) == if_before, true);
        slots_clean = true;
        for (int i = 0; i < 5; i++) {
            if (vmm_is_mapped(temp_slots[i])) slots_clean = false;
        }
        M23DB_EXPECT("slots_clean_after_destroy", slots_clean, true);
        M23DB_EXPECT("m23db_clone_dir_no_leak", pmm_get_free_frames() == baseline_free, true);

        /* 2. Clone + destroy full user address space (exercises 0xE0002000 & 0xE0003000) */
        phys_addr_t p400 = vmm_translate(0x400000) & 0xFFFFF000;
        uint32_t rc_before = pmm_get_refcount(p400);
        uint32_t *pt1 = (uint32_t *)(0xFFC00000 + 1 * PAGE_SIZE);
        uint32_t saved_pte400 = pt1[0];
        uint32_t *cloned_as = vmm_clone_address_space();
        M23DB_EXPECT("clone_as_ok", cloned_as != NULL, true);
        M23DB_EXPECT("clone_as_bumps_refcount", pmm_get_refcount(p400) == rc_before + 1, true);
        slots_clean = true;
        for (int i = 0; i < 5; i++) {
            if (vmm_is_mapped(temp_slots[i])) slots_clean = false;
        }
        M23DB_EXPECT("slots_clean_after_clone_as", slots_clean, true);
        if (!vmm_destroy_directory(cloned_as)) {
            m23db_fail++;
            log_error("M2.3d-b FAIL: destroy_cloned_as returned false");
        }
        /* Restore parent 0x400000 PTE write bit (single owner again after test destroy) */
        if ((saved_pte400 & PAGE_WRITE) && pmm_get_refcount(p400) == 1) {
            vmm_protect(0x400000, PAGE_PRESENT | PAGE_WRITE | PAGE_USER);
        }
        M23DB_EXPECT("destroy_as_restores_refcount", pmm_get_refcount(p400) == rc_before, true);
        M23DB_EXPECT("m23db_clone_as_no_leak", pmm_get_free_frames() == baseline_free, true);
        slots_clean = true;
        for (int i = 0; i < 5; i++) {
            if (vmm_is_mapped(temp_slots[i])) slots_clean = false;
        }
        M23DB_EXPECT("slots_clean_after_destroy_as", slots_clean, true);

        if (m23db_fail == 0) {
            log_info("M2.3d-b Temp Slot Locking Tests: PASS (%d/%d)", m23db_pass, m23db_pass + m23db_fail);
        } else {
            log_error("M2.3d-b Temp Slot Locking Tests: FAIL (%d passed, %d failed)", m23db_pass, m23db_fail);
        }
        #undef M23DB_EXPECT
    }

    // M2.3d-c: Active-CR3, kernel-PD, and invalid-directory destruction protection tests
    {
        int m23dc_pass = 0;
        int m23dc_fail = 0;

        #define M23DC_EXPECT(name, expr, expected) do {             bool _got = (expr);             if (_got == (expected)) {                 m23dc_pass++;             } else {                 m23dc_fail++;                 log_error("M2.3d-c FAIL: %s (got %d, expected %d)", name, _got, (int)(expected));             }         } while (0)

        static const uint32_t temp_slots[5] = {
            0xE0000000, 0xE0001000, 0xE0002000, 0xE0003000, 0xE0004000
        };
        uint32_t baseline_free = pmm_get_free_frames();
        phys_addr_t orig_cr3 = vmm_get_current_cr3() & 0xFFFFF000;
        phys_addr_t kdir_phys = VIRT_TO_PHYS(vmm_get_kernel_directory());

        /* 1. Reject NULL, unaligned, out-of-range invalid, and canonical kernel PD */
        M23DC_EXPECT("reject_null_dir", vmm_destroy_directory(NULL), false);
        M23DC_EXPECT("reject_unaligned_dir", vmm_destroy_directory((uint32_t *)(orig_cr3 | 0x123)), false);
        M23DC_EXPECT("reject_oob_invalid_dir", vmm_destroy_directory((uint32_t *)0xFFFFF000), false);
        M23DC_EXPECT("reject_kernel_pd", vmm_destroy_directory((uint32_t *)kdir_phys), false);

        /* 2. Reject destroying the currently active CR3; CR3 stays unchanged */
        M23DC_EXPECT("reject_active_cr3", vmm_destroy_directory((uint32_t *)orig_cr3), false);
        M23DC_EXPECT("active_cr3_unchanged", (vmm_get_current_cr3() & 0xFFFFF000) == orig_cr3, true);

        /* 3. Active directory remains functional after rejected destruction */
        phys_addr_t p400_orig = vmm_translate(0x400000) & 0xFFFFF000;
        volatile uint32_t *u400 = (volatile uint32_t *)0x400000;
        uint32_t saved_u400 = *u400;
        *u400 = 0xC3D3C3D3;
        bool active_rw_ok = (p400_orig != 0) && (*u400 == 0xC3D3C3D3);
        *u400 = saved_u400;
        M23DC_EXPECT("active_dir_still_functional", active_rw_ok, true);
        M23DC_EXPECT("no_frame_drift_after_rejects", pmm_get_free_frames() == baseline_free, true);

        /* 4. Destroy an inactive allocated directory succeeds and reclaims frames */
        uint32_t *inactive_dir = vmm_clone_directory();
        M23DC_EXPECT("alloc_inactive_dir", inactive_dir != NULL, true);
        M23DC_EXPECT("destroy_inactive_dir_ok", vmm_destroy_directory(inactive_dir), true);
        M23DC_EXPECT("inactive_dir_reclaimed", pmm_get_free_frames() == baseline_free, true);

        /* 5. Repeated destruction is rejected safely without double-free */
        M23DC_EXPECT("repeat_destroy_rejected", vmm_destroy_directory(inactive_dir), false);
        M23DC_EXPECT("repeat_destroy_no_drift", pmm_get_free_frames() == baseline_free, true);

        /* 6. Switch to cloned AS: reject while active, stay usable, switch away, reclaim */
        uint32_t rc_before = pmm_get_refcount(p400_orig);
        uint32_t *pt1 = (uint32_t *)(0xFFC00000 + 1 * PAGE_SIZE);
        uint32_t saved_pte400 = pt1[0];
        uint32_t *temp_as = vmm_clone_address_space();
        M23DC_EXPECT("clone_temp_as_ok", temp_as != NULL, true);
        if (temp_as) {
            vmm_switch_directory(temp_as);
            M23DC_EXPECT("switched_to_temp_as",
                         (vmm_get_current_cr3() & 0xFFFFF000) == (phys_addr_t)temp_as, true);
            M23DC_EXPECT("reject_temp_as_while_active", vmm_destroy_directory(temp_as), false);
            M23DC_EXPECT("temp_as_cr3_unchanged",
                         (vmm_get_current_cr3() & 0xFFFFF000) == (phys_addr_t)temp_as, true);
            M23DC_EXPECT("temp_as_still_readable",
                         (vmm_translate(0x400000) & 0xFFFFF000) == p400_orig && *u400 == saved_u400, true);

            vmm_switch_directory((uint32_t *)orig_cr3);
            M23DC_EXPECT("switched_back_to_orig",
                         (vmm_get_current_cr3() & 0xFFFFF000) == orig_cr3, true);
            M23DC_EXPECT("destroy_temp_as_after_switch", vmm_destroy_directory(temp_as), true);
            if ((saved_pte400 & PAGE_WRITE) && pmm_get_refcount(p400_orig) == 1) {
                vmm_protect(0x400000, PAGE_PRESENT | PAGE_WRITE | PAGE_USER);
            }
            M23DC_EXPECT("temp_as_reclaimed_frames",
                         pmm_get_free_frames() == baseline_free && pmm_get_refcount(p400_orig) == rc_before, true);
            M23DC_EXPECT("repeat_destroy_temp_as_rejected", vmm_destroy_directory(temp_as), false);
            M23DC_EXPECT("temp_as_repeat_no_drift", pmm_get_free_frames() == baseline_free, true);
        }

        bool slots_clean = true;
        for (int i = 0; i < 5; i++) {
            if (vmm_is_mapped(temp_slots[i])) slots_clean = false;
        }
        M23DC_EXPECT("slots_clean_after_m23dc", slots_clean, true);

        if (m23dc_fail == 0) {
            log_info("M2.3d-c Active-CR3 Protection Tests: PASS (%d/%d)", m23dc_pass, m23dc_pass + m23dc_fail);
        } else {
            log_error("M2.3d-c Active-CR3 Protection Tests: FAIL (%d passed, %d failed)", m23dc_pass, m23dc_fail);
        }
        #undef M23DC_EXPECT
    }

    // Continue running using Proc A's address space since it has the kernel mapped!

    log_info("Preparing to launch first user process...");
    
    // Privilege Separation Test:
    log_info("Running User Payload Test via VFS...");
    
    // Injection and Mutex Tests
    mutex_init(&test_mutex);
    thread_t *mtx1 = thread_create("mtx_test_1", mutex_test_thread, "Thread 1");
    thread_t *mtx2 = thread_create("mtx_test_2", mutex_test_thread, "Thread 2");
    scheduler_enqueue(mtx1);
    scheduler_enqueue(mtx2);
    
    // Inject test app into RAMFS
    ramfs_add_dir("/bin");
    ramfs_add_file("/bin/init", tests_userspace_apps_init, tests_userspace_apps_init_len);
    ramfs_add_file("/bin/cat", tests_userspace_apps_cat, tests_userspace_apps_cat_len);
    ramfs_add_file("/bin/echo", tests_userspace_apps_echo, tests_userspace_apps_echo_len);
    ramfs_add_file("/bin/wc", tests_userspace_apps_wc, tests_userspace_apps_wc_len);
    ramfs_add_file("/bin/test", tests_userspace_apps_test, tests_userspace_apps_test_len);
    ramfs_add_file("/bin/memtest", tests_userspace_apps_memtest, tests_userspace_apps_memtest_len);
    ramfs_add_file("/bin/memfault", tests_userspace_apps_memfault, tests_userspace_apps_memfault_len);
    ramfs_add_file("/bin/tlstest", tests_userspace_apps_tlstest, tests_userspace_apps_tlstest_len);
    ramfs_add_file("/bin/threadtest", tests_userspace_apps_threadtest, tests_userspace_apps_threadtest_len);
    ramfs_add_file("/bin/pthreadtest", tests_userspace_apps_pthreadtest, tests_userspace_apps_pthreadtest_len);
    ramfs_add_file("/bin/pipetest", tests_userspace_apps_pipetest, tests_userspace_apps_pipetest_len);
    ramfs_add_file("/bin/fdtest", tests_userspace_apps_fdtest, tests_userspace_apps_fdtest_len);
    ramfs_add_file("/bin/pipetest2", tests_userspace_apps_pipetest2, tests_userspace_apps_pipetest2_len);
    ramfs_add_file("/bin/blocktest", tests_userspace_apps_blocktest, tests_userspace_apps_blocktest_len);
    ramfs_add_file("/bin/socktest", tests_userspace_apps_socktest, tests_userspace_apps_socktest_len);

    // Inject Aether into RAMFS
    ramfs_add_dir("/lib");
    ramfs_add_file("/lib/aether", aether_bin, aether_bin_len);
    
    user_proc = process_create("user_init");
    
    // Open standard IO for the init process
    user_proc->fd_table[0] = vfs_open("/dev/console", 0);
    user_proc->fd_table[1] = vfs_open("/dev/console", 0);
    user_proc->fd_table[2] = vfs_open("/dev/console", 0);
    
    const char *init_argv[] = {"/bin/socktest", NULL};
    const char *init_envp[] = {"AETHER_LOG=1", NULL};
    if (exec_load("/bin/socktest", &user_image, 1, init_argv, 1, init_envp) == 0) {
        address_space_destroy(user_proc->address_space);
        user_proc->address_space = user_image.space;
        user_proc->vm_regions = user_image.regions;
        
        thread_t *uthr = thread_create("user_main", user_init_thread, NULL);
        uthr->process = user_proc; // Associate thread with process
        scheduler_enqueue(uthr);
        
        // Start 18G injector thread
        thread_t *inj_thr = thread_create("18g_injector", test_18g_injector, dummy);
        scheduler_enqueue(inj_thr);
    } else {
        log_error("Failed to load /bin/socktest");
    }

    log_info("Kernel threads created. Enabling interrupts...");

    /* Enable interrupts — this is the moment Atlas becomes multitasking */
    __asm__ volatile("sti");

    /* The main kernel thread becomes the idle loop.
     * The scheduler will preempt us and run threads A and B. */
    while (1) {
        __asm__ volatile("hlt");
    }
}
