/*
 * GPU Passthrough checker
 * (c)Chienoki
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

/* ── VFIO ──────────────────────────────────────────────────────────────── */
/* Inline the minimum VFIO structs so the program can compiles without linux/vfio.h installed.  */

#ifndef VFIO_TYPE
#define VFIO_TYPE                    (';')
#define VFIO_BASE                    100
#define VFIO_GROUP_GET_STATUS        _IO(VFIO_TYPE, VFIO_BASE + 3)
#define VFIO_GROUP_FLAGS_VIABLE      (1 << 0)
struct vfio_group_status {
    uint32_t argsz;
    uint32_t flags;
};
#endif

/* ── PCI class codes worth naming ──────────────────────────────────────── */
#define PCI_CLASS_VGA        0x0300
#define PCI_CLASS_AUDIO      0x0403
#define PCI_CLASS_USB        0x0c03
#define PCI_CLASS_NVME       0x0108
#define PCI_CLASS_PCIE_BRIDGE 0x0604

/* ── ACS Extended Capability ID ────────────────────────────────────────── */
#define PCI_EXT_CAP_ACS_ID   0x000D
#define ACS_CTRL_OFFSET      6        /* ACS Control register within cap   */
/* Bits that the override patch forces on: SV|TB|RR|CR|EC|UF = 0x3F */
#define ACS_OVERRIDE_MASK    0x003F

/* ── Colour codes ──────────────────────────────────────────────────────── */
#define COL_RESET  "\033[0m"
#define COL_BOLD   "\033[1m"
#define COL_RED    "\033[31m"
#define COL_GREEN  "\033[32m"
#define COL_YELLOW "\033[33m"
#define COL_CYAN   "\033[36m"
#define COL_GRAY   "\033[90m"

/* ═══════════════════════════════════════════════════════════════════════ */
/*  Data structures                                                        */
/* ═══════════════════════════════════════════════════════════════════════ */

#define MAX_DEVICES_PER_GROUP  64
#define MAX_GROUPS             256

typedef struct {
    char bdf[256];          /* e.g. "0000:01:00.0" or "10000:e0:06.0"     */
    char name[256];         /* lspci-style description from modalias/label */
    uint16_t vendor;
    uint16_t device_id;
    uint16_t pci_class;
    int  has_acs_native;    /* 1 = hardware ACS cap present                */
    int  acs_override;      /* 1 = override patch forced bits              */
    int  acs_ctrl_val;      /* raw ACS Control register value              */
} PciDevice;

typedef struct {
    int        id;
    PciDevice  devs[MAX_DEVICES_PER_GROUP];
    int        dev_count;
    int        vfio_viable;    /* -1 = not checked, 0 = no, 1 = yes       */
    int        is_companion;   /* GPU+Audio pair — acceptable shared group */
    int        is_pch;         /* PCH/platform hub devices                 */
    int        is_vmd;         /* Intel VMD managed controller group       */
    int        needs_acs;      /* would benefit from ACS / override        */
    char       verdict[64];    /* final human-readable verdict             */
} IommuGroup;

static IommuGroup groups[MAX_GROUPS];
static int        group_count = 0;
static int        acs_override_in_dmesg = -1;  /* -1 = unchecked          */

/* ═══════════════════════════════════════════════════════════════════════ */
/*  Assists                                                                */
/* ═══════════════════════════════════════════════════════════════════════ */

static int cmp_group_id(const void *a, const void *b) {
    return ((IommuGroup*)a)->id - ((IommuGroup*)b)->id;
}

static int cmp_dirent(const void *a, const void *b) {
    return strcmp((*(struct dirent **)a)->d_name,
                  (*(struct dirent **)b)->d_name);
}

/* Read a sysfs file into buf (returns 0 on success) */
static int sysfs_read(const char *path, char *buf, size_t len) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, len - 1, f);
    buf[n] = '\0';
    /* strip trailing newline */
    if (n > 0 && buf[n-1] == '\n') buf[n-1] = '\0';
    fclose(f);
    return 0;
}

/* Read PCI vendor:device class from sysfs */
static void read_pci_ids(PciDevice *d) {
    char path[512], buf[32];

    snprintf(path, sizeof(path),
             "/sys/bus/pci/devices/%s/vendor", d->bdf);
    if (sysfs_read(path, buf, sizeof(buf)) == 0)
        d->vendor = (uint16_t)strtol(buf, NULL, 16);

    snprintf(path, sizeof(path),
             "/sys/bus/pci/devices/%s/device", d->bdf);
    if (sysfs_read(path, buf, sizeof(buf)) == 0)
        d->device_id = (uint16_t)strtol(buf, NULL, 16);

    snprintf(path, sizeof(path),
             "/sys/bus/pci/devices/%s/class", d->bdf);
    if (sysfs_read(path, buf, sizeof(buf)) == 0)
        /* class sysfs gives 0xCCSSPP — we want CC:SS only */
        d->pci_class = (uint16_t)(strtol(buf, NULL, 16) >> 8);

    /* Best-effort human name from modalias */
    snprintf(path, sizeof(path),
             "/sys/bus/pci/devices/%s/label", d->bdf);
    if (sysfs_read(path, d->name, sizeof(d->name)) != 0) {
        snprintf(d->name, sizeof(d->name),
                 "%04x:%04x (class %04x)",
                 d->vendor, d->device_id, d->pci_class);
    }
}

/* ═══════════════════════════════════════════════════════════════════════ */
/*  Enumerate /sys/kernel/iommu_groups/                                    */
/* ═══════════════════════════════════════════════════════════════════════ */

static void enumerate_groups(void) {
    const char *base = "/sys/kernel/iommu_groups";
    DIR *dbase = opendir(base);
    if (!dbase) {
        fprintf(stderr, COL_RED
                "ERROR: Cannot open %s\n"
                "       Is IOMMU enabled? (intel_iommu=on / amd_iommu=on)\n"
                COL_RESET, base);
        exit(1);
    }

    struct dirent *gent;
    while ((gent = readdir(dbase)) && group_count < MAX_GROUPS) {
        if (gent->d_name[0] == '.') continue;

        int gid = atoi(gent->d_name);
        IommuGroup *g = &groups[group_count++];
        memset(g, 0, sizeof(*g));
        g->id          = gid;
        g->vfio_viable = -1;

        /* Enumerate devices within this group */
        char dev_path[512];
        snprintf(dev_path, sizeof(dev_path), "%s/%d/devices", base, gid);
        DIR *ddev = opendir(dev_path);
        if (!ddev) continue;

        /* Collect and sort device entries for deterministic output */
        struct dirent *entries[MAX_DEVICES_PER_GROUP];
        int ec = 0;
        struct dirent *dent;
        while ((dent = readdir(ddev)) && ec < MAX_DEVICES_PER_GROUP) {
            if (dent->d_name[0] == '.') continue;
            entries[ec++] = dent;
        }
        qsort(entries, ec, sizeof(*entries), cmp_dirent);

        for (int i = 0; i < ec; i++) {
            PciDevice *d = &g->devs[g->dev_count++];
            memset(d, 0, sizeof(*d));
            snprintf(d->bdf, sizeof(d->bdf), "%s", entries[i]->d_name);
            d->has_acs_native = -1;
            d->acs_override   = -1;
            read_pci_ids(d);
        }
        closedir(ddev);
    }
    closedir(dbase);

    qsort(groups, group_count, sizeof(IommuGroup), cmp_group_id);
}

/* ═══════════════════════════════════════════════════════════════════════ */
/*  VFIO kernel viability check                                            */
/* ═══════════════════════════════════════════════════════════════════════ */

static void check_vfio(IommuGroup *g) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/vfio/%d", g->id);

    int fd = open(path, O_RDWR);
    if (fd < 0) {
        /* Not available: vfio-pci not bound, or /dev/vfio not present */
        g->vfio_viable = -1;
        return;
    }

    struct vfio_group_status st = { .argsz = sizeof(st) };
    if (ioctl(fd, VFIO_GROUP_GET_STATUS, &st) == 0)
        g->vfio_viable = (st.flags & VFIO_GROUP_FLAGS_VIABLE) ? 1 : 0;

    close(fd);
}

/* ═══════════════════════════════════════════════════════════════════════ */
/*  ACS capability detection in PCI config space                           */
/* ═══════════════════════════════════════════════════════════════════════ */

static void check_acs_config(PciDevice *d) {
    char path[512];
    snprintf(path, sizeof(path),
             "/sys/bus/pci/devices/%s/config", d->bdf);

    FILE *f = fopen(path, "rb");
    if (!f) {
        d->has_acs_native = 0;
        d->acs_override   = 0;
        return;
    }

    /* Walk PCIe Extended Configuration Space (0x100 – 0xFFF) */
    uint32_t header;
    int offset = 0x100;

    d->has_acs_native = 0;
    d->acs_override   = 0;

    while (offset >= 0x100 && offset < 0x1000) {
        if (fseek(f, offset, SEEK_SET) != 0) break;
        if (fread(&header, 4, 1, f) != 1)    break;

        uint16_t cap_id  =  header        & 0xFFFF;
        uint16_t nxt_off = (header >> 20) & 0x0FFC;  /* bits 31:20, DWORD-aligned */

        if (cap_id == PCI_EXT_CAP_ACS_ID) {
            d->has_acs_native = 1;

            /* ACS Control register is at cap_offset + 6 */
            uint16_t ctrl = 0;
            if (fseek(f, offset + ACS_CTRL_OFFSET, SEEK_SET) == 0) {
                if (fread(&ctrl, 2, 1, f) != 1) ctrl = 0;
            }

            d->acs_ctrl_val = ctrl;
            (void)ctrl; /* silence unused-but-set on some compilers */

            /*
             * ACS override patch sets all six low bits unconditionally:
             *   Bit 0: Source Validation (SV)
             *   Bit 1: Translation Blocking (TB)
             *   Bit 2: P2P Request Redirect (RR)
             *   Bit 3: P2P Completion Redirect (CR)
             *   Bit 4: Upstream Forwarding Enable (UF)
             *   Bit 5: P2P Egress Control (EC)
             * The patch forces 0x3F; native hardware sets only what it supports.
             */
            d->acs_override = ((ctrl & ACS_OVERRIDE_MASK) == ACS_OVERRIDE_MASK)
                              ? 1 : 0;
            break;
        }

        if (nxt_off == 0 || nxt_off <= (uint16_t)offset) break;
        offset = nxt_off;
    }

    fclose(f);
}

/* ═══════════════════════════════════════════════════════════════════════ */
/*  Dmesg / kmsg fingerprint for ACS override patch                        */
/* ═══════════════════════════════════════════════════════════════════════ */

static int scan_dmesg_for_acs(void) {
    /* Try /dev/kmsg first (most reliable, no buffer overflow) */
    int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        char line[2048];
        ssize_t n;
        while ((n = read(fd, line, sizeof(line) - 1)) > 0) {
            line[n] = '\0';
            if (strstr(line, "overriding ACS") ||
                strstr(line, "acs_override")   ||
                strstr(line, "pcie_acs_override")) {
                close(fd);
                return 1;
            }
        }
        close(fd);
        return 0;
    }

    /* Fallback: pipe through dmesg */
    FILE *p = popen("dmesg 2>/dev/null", "r");
    if (!p) return -1;
    char line[2048];
    int found = 0;
    while (fgets(line, sizeof(line), p)) {
        if (strstr(line, "overriding ACS") ||
            strstr(line, "acs_override")   ||
            strstr(line, "pcie_acs_override")) {
            found = 1;
            break;
        }
    }
    pclose(p);
    return found;
}

/* ═══════════════════════════════════════════════════════════════════════ */
/*  Stage 5 — Group classification heuristics                              */
/* ═══════════════════════════════════════════════════════════════════════ */

/*
 * A GPU + its companion HDMI/DP audio in the same group is normal and
 * acceptable for passthrough — the audio follows the GPU automatically.
 * Detect this pattern: exactly 2 devices, one VGA-class, one audio-class,
 * same vendor.
 */
static int is_gpu_audio_pair(IommuGroup *g) {
    if (g->dev_count != 2) return 0;
    PciDevice *a = &g->devs[0], *b = &g->devs[1];
    int has_gpu   = (a->pci_class == PCI_CLASS_VGA   || b->pci_class == PCI_CLASS_VGA);
    int has_audio = (a->pci_class == PCI_CLASS_AUDIO  || b->pci_class == PCI_CLASS_AUDIO);
    int same_vend = (a->vendor == b->vendor);
    return has_gpu && has_audio && same_vend;
}

/*
 * PCH (Platform Controller Hub) groups typically bundle serial controllers,
 * SMBus, audio, ISA bridges — all Intel 86xx devices with no passthrough value.
 * Heuristic: all devices share vendor 0x8086 and none are VGA/NVMe.
 */
static int is_pch_group(IommuGroup *g) {
    if (g->dev_count < 2) return 0;
    for (int i = 0; i < g->dev_count; i++) {
        PciDevice *d = &g->devs[i];
        if (d->vendor != 0x8086) return 0;
        if (d->pci_class == PCI_CLASS_VGA)  return 0;
        if (d->pci_class == PCI_CLASS_NVME) return 0;
    }
    return 1;
}

/*
 * VMD (Volume Management Device) groups the NVMe drives it controls.
 * Look for Intel 8086:09ab or any device with class RST/VMD (0x0104).
 */
static int is_vmd_group(IommuGroup *g) {
    for (int i = 0; i < g->dev_count; i++) {
        PciDevice *d = &g->devs[i];
        /* RST VMD controller class 0x0104, or known VMD device ID */
        if (d->vendor == 0x8086 &&
            (d->pci_class == 0x0104 || d->device_id == 0x09ab ||
             d->device_id == 0xa77f || d->device_id == 0x467f))
            return 1;
    }
    return 0;
}

static void classify_groups(void) {
    acs_override_in_dmesg = scan_dmesg_for_acs();

    for (int i = 0; i < group_count; i++) {
        IommuGroup *g = &groups[i];

        /* Check VFIO viability */
        check_vfio(g);

        /* Check ACS on every device in group */
        for (int j = 0; j < g->dev_count; j++)
            check_acs_config(&g->devs[j]);

        /* Classify */
        g->is_companion = is_gpu_audio_pair(g);
        g->is_pch       = is_pch_group(g);
        g->is_vmd       = is_vmd_group(g);

        /* Determine need for ACS */
        g->needs_acs = (g->dev_count > 1 &&
                        !g->is_companion  &&
                        !g->is_pch        &&
                        !g->is_vmd);

        /* Verdict */
        if (g->dev_count == 1) {
            strcpy(g->verdict, "ISOLATED");
        } else if (g->is_companion) {
            strcpy(g->verdict, "OK (GPU+Audio pair)");
        } else if (g->is_pch) {
            strcpy(g->verdict, "PCH bundle — normal, not passthroughable");
        } else if (g->is_vmd) {
            strcpy(g->verdict, "VMD managed — use VMD passthrough instead");
        } else {
            /* Check if ACS override has split this group */
            int any_override = 0;
            for (int j = 0; j < g->dev_count; j++)
                if (g->devs[j].acs_override == 1) any_override = 1;

            if (any_override || acs_override_in_dmesg == 1)
                strcpy(g->verdict, "SHARED — ACS override active (forced split)");
            else {
                /* Check native ACS */
                int any_native = 0;
                for (int j = 0; j < g->dev_count; j++)
                    if (g->devs[j].has_acs_native == 1) any_native = 1;

                if (any_native)
                    strcpy(g->verdict, "SHARED — native ACS present but not isolating");
                else
                    strcpy(g->verdict, "SHARED — no ACS, needs override patch or slot change");
            }
        }
    }
}

/* ═══════════════════════════════════════════════════════════════════════ */
/*  Output                                                                 */
/* ═══════════════════════════════════════════════════════════════════════ */

static const char *pci_class_name(uint16_t cls) {
    switch (cls) {
        case 0x0300: return "VGA controller";
        case 0x0301: return "XGA controller";
        case 0x0302: return "3D controller";
        case 0x0403: return "Audio device";
        case 0x0c03: return "USB controller";
        case 0x0108: return "NVMe SSD";
        case 0x0104: return "RAID controller";
        case 0x0604: return "PCIe bridge";
        case 0x0601: return "ISA bridge";
        case 0x0c05: return "SMBus";
        case 0x0c80: return "Serial bus controller";
        case 0x0780: return "Communication controller";
        case 0x0880: return "System peripheral";
        case 0x0500: return "RAM memory";
        case 0x0280: return "Network controller";
        case 0x0200: return "Ethernet controller";
        case 0xff00: return "Unassigned class";
        default:     return "Device";
    }
}

static void print_report(void) {
    printf("\n" COL_BOLD
           "═══════════════════════════════════════════════════════════\n"
           "  IOMMU Group Isolation Report\n"
           "═══════════════════════════════════════════════════════════\n"
           COL_RESET);

    if (acs_override_in_dmesg == 1)
        printf(COL_YELLOW
               "  ⚠  ACS override patch detected in kernel log\n"
               COL_RESET);
    else if (acs_override_in_dmesg == 0)
        printf(COL_GRAY
               "  ✓  No ACS override patch found in kernel log\n"
               COL_RESET);
    else
        printf(COL_GRAY
               "  ?  Could not read kernel log (run as root for full info)\n"
               COL_RESET);

    printf("\n");

    int isolated   = 0, problematic = 0, ok_shared = 0;

    for (int i = 0; i < group_count; i++) {
        IommuGroup *g = &groups[i];

        /* Pick colour for verdict */
        const char *vcol;
        if (strncmp(g->verdict, "ISOLATED", 8) == 0)
            vcol = COL_GREEN;
        else if (strncmp(g->verdict, "OK", 2) == 0)
            vcol = COL_GREEN;
        else if (strncmp(g->verdict, "PCH", 3) == 0 ||
                 strncmp(g->verdict, "VMD", 3) == 0)
            vcol = COL_GRAY;
        else if (strstr(g->verdict, "override"))
            vcol = COL_YELLOW;
        else
            vcol = COL_RED;

        printf(COL_BOLD "Group %3d" COL_RESET
               " [%s%s" COL_RESET "]  %d device%s\n",
               g->id,
               vcol, g->verdict,
               g->dev_count, g->dev_count == 1 ? "" : "s");

        /* Device list */
        for (int j = 0; j < g->dev_count; j++) {
            PciDevice *d = &g->devs[j];
            printf("           %s  %04x:%04x  %s\n",
                   d->bdf, d->vendor, d->device_id,
                   pci_class_name(d->pci_class));

            /* ACS details if relevant */
            if (g->needs_acs) {
                if (d->has_acs_native == 1)
                    printf("             " COL_CYAN
                           "ACS: native (ctrl=0x%04x)%s\n" COL_RESET,
                           d->acs_ctrl_val,
                           d->acs_override ? "  ← override bits set" : "");
                else if (d->has_acs_native == 0)
                    printf("             " COL_YELLOW
                           "ACS: not present\n" COL_RESET);
            }
        }

        /* VFIO check result */
        if (g->vfio_viable == 1)
            printf("           " COL_GREEN
                   "VFIO: kernel confirms group is viable\n" COL_RESET);
        else if (g->vfio_viable == 0)
            printf("           " COL_RED
                   "VFIO: kernel says group NOT viable\n" COL_RESET);

        /* Recommendations */
        if (g->needs_acs &&
            !strstr(g->verdict, "override") &&
            !strstr(g->verdict, "native")) {
            printf("           " COL_YELLOW
                   "→ Fix: pcie_acs_override=downstream,multifunction"
                   " in kernel cmdline\n" COL_RESET);
            printf("           " COL_YELLOW
                   "→ Alt: move device to a different PCIe slot\n"
                   COL_RESET);
        }

        printf("\n");

        /* Stats */
        if (strncmp(g->verdict, "ISOLATED", 8) == 0 ||
            strncmp(g->verdict, "OK", 2) == 0)
            isolated++;
        else if (strncmp(g->verdict, "PCH", 3) == 0 ||
                 strncmp(g->verdict, "VMD", 3) == 0)
            ok_shared++;
        else
            problematic++;
    }

    /* Summary */
    printf(COL_BOLD
           "───────────────────────────────────────────────────────────\n"
           "  Summary\n"
           "───────────────────────────────────────────────────────────\n"
           COL_RESET);
    printf("  " COL_GREEN "✓ Passthrough-ready groups : %d\n" COL_RESET, isolated);
    printf("  " COL_GRAY  "  Platform/VMD groups       : %d\n" COL_RESET, ok_shared);
    printf("  " COL_RED   "✗ Problematic groups        : %d\n" COL_RESET, problematic);

    if (problematic > 0) {
        printf("\n" COL_BOLD "  Recommended actions:\n" COL_RESET);
        printf("    1. Apply ACS override patch kernel parameter:\n");
        printf("       " COL_CYAN
               "pcie_acs_override=downstream,multifunction\n" COL_RESET);
        printf("    2. Or move conflicting device to an isolated PCIe slot\n");
        printf("    3. Or use VFIO stub driver and re-check VFIO viability\n");
    }

    if (acs_override_in_dmesg == 1) {
        printf("\n" COL_YELLOW
               "  ⚠  ACS override is active — this reduces IOMMU security.\n"
               "     Devices in the same group may still DMA into each other.\n"
               "     Only use for trusted hardware.\n" COL_RESET);
    }

    printf("\n");
}

/* ═══════════════════════════════════════════════════════════════════════ */
/*  main                                                                   */
/* ═══════════════════════════════════════════════════════════════════════ */

int main(void) {
    if (geteuid() != 0) {
        fprintf(stderr,
                COL_YELLOW
                "Warning: not running as root.\n"
                "  VFIO ioctl and /dev/kmsg checks will be skipped.\n"
                "  Run with sudo for complete results.\n\n"
                COL_RESET);
    }

    printf(COL_BOLD COL_CYAN
           "iommu_check — Universal IOMMU Isolation Checker\n"
           COL_RESET);

    enumerate_groups();

    if (group_count == 0) {
        fprintf(stderr,
                COL_RED
                "No IOMMU groups found.\n"
                "Enable IOMMU: add intel_iommu=on (or amd_iommu=on) to "
                "your kernel command line.\n"
                COL_RESET);
        return 1;
    }

    printf(COL_GRAY "Scanning %d groups...\n" COL_RESET, group_count);
    classify_groups();
    print_report();

    return 0;
}
