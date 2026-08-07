import subprocess
import sys

# Necessary packages
PACKAGES = [
    "libvirt-daemon-system",
    "libvirt-clients",
    "qemu-kvm",
    "qemu-utils",
    "virt-manager",
    "ovmf",
]

def check_virtualization():
    """Check if CPU virtualization and IOMMU are enabled"""
    print("[*] Checking CPU virtualization support.,")

    with open("/proc/cpuinfo", "r") as f:
        cpuinfo = f.read()

    if "GenuineIntel" in cpuinfo:
        model = "Intel"
        iommu_keyword = "VT-d"
    elif "AuthenticAMD" in cpuinfo:
        model = "AMD"
        iommu_keyword = "AMD-Vi"
    else:
        print("[x] Not supported CPU XP.,")
        sys.exit(1)

    print(f"[*] Detected CPU model: {model}.,")

    virt_check = subprocess.run(
        ["egrep", "-c", "(vmx|svm)", "/proc/cpuinfo"],
        capture_output=True, text=True
    )
    if int(virt_check.stdout.strip()) == 0:
        """Telling user that the CPU is not virt, can't progress further"""
        print(f"[x] Virtualization is NOT enabled on your CPU.,")
        print(f"[!] Please enable {model} virtualization in your BIOS/UEFI settings and reboot.,")
        sys.exit(1)

    print(f"[o] CPU virtualization is enabled.,")

    iommu_check = subprocess.run(
        ["dmesg"],
        capture_output=True, text=True
    )

    if iommu_keyword not in iommu_check.stdout:
        print(f"[x] IOMMU ({iommu_keyword}) is NOT detected.,")
        print(f"[!] Please enable {iommu_keyword} in your BIOS/UEFI")
        sys.exit(1)

    print(f"[o] IOMMU ({iommu_keyword}) is enabled.,")
    print("[o] 2nd step completed.,")

def install_packages():
    """Packages that are required for GPU passthrough, which included KVM VM"""
    print("[*] Installing libvirt, kvm, utils, virt manager and ovmf.,")
    cmd = [
        "sudo", "apt-get", "install", "-y",
        *PACKAGES
    ]
    result = subprocess.run(cmd, check=True)
    print("[o] 1st step completed.,")
    return result


def enable_iommu():
    """Add IOMMU kernel parameter via kernelstub"""
    print("[*] Enabling IOMMU kernel parameter.,")

    with open("/proc/cpuinfo", "r") as f:
        cpuinfo = f.read()

    if "GenuineIntel" in cpuinfo:
        iommu_param = "intel_iommu=on"
    elif "AuthenticAMD" in cpuinfo:
        iommu_param = "amd_iommu=on"
    else:
        print("[x] Unsupported CPU model, cant set IOMMU parameter XP.,")
        sys.exit(1)

    result = subprocess.run(
        ["sudo", "kernelstub", "--add-options", iommu_param],
        check=True
    )
    print(f"[o] IOMMU parameter '{iommu_param}' added.,")
    print("[o] 3rd step completed. Please reboot for changes to take effect.,")
    return result


def check_iommu_groups():
    """Ask user if IOMMU groups are isolated"""
    print("[*] Detecting IOMMU groups.,")

    iommu_script = """
    for d in /sys/kernel/iommu_groups/*/devices/*; do
        n=${d#*/iommu_groups/*}; n=${n%%/*}
        printf 'IOMMU Group %s ' "$n"
        lspci -nns "${d##*/}"
    done
    """

    result = subprocess.run(
        ["bash", "-c", iommu_script],
        capture_output=True, text=True
    )

    # Print groups so user can see and judge for themselves
    print("\n--- IOMMU Groups ---")
    print(result.stdout)
    print("--------------------\n")

    # Simply ask the user
    answer = input("[?] Are your GPU IOMMU groups isolated/separated? (Y/N): ").strip().lower()

    if answer == "n":
        print("[!] ACS Override Patch is required. Progress terminated XP.,")
    elif answer == "y":
        print("[o] You are being trusted, process to continue.,")
        print("[o] 4th step completed.,")
    else:
        print("[x] Invalid input. Please type Y or N.,")
        sys.exit(1)


if __name__ == "__main__":
    check_virtualization()   # Stops if virt not enabled
    install_packages()       # Installs required packages
    enable_iommu()           # Adds IOMMU kernel parameter
    check_iommu_groups()     # Detects IOMMU groups
