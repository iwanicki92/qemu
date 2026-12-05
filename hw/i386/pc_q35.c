/*
 * Q35 chipset based pc system emulator
 *
 * Copyright (c) 2003-2004 Fabrice Bellard
 * Copyright (c) 2009, 2010
 *               Isaku Yamahata <yamahata at valinux co jp>
 *               VA Linux Systems Japan K.K.
 * Copyright (C) 2012 Jason Baron <jbaron@redhat.com>
 *
 * This is based on pc.c, but heavily modified.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hw/acpi/acpi.h"
#include "hw/char/parallel-isa.h"
#include "hw/core/loader.h"
#include "hw/i2c/smbus_eeprom.h"
#include "hw/rtc/mc146818rtc.h"
#include "system/tcg.h"
#include "system/kvm.h"
#include "hw/i386/kvm/clock.h"
#include "hw/pci-host/amd_nb.h"
#include "hw/pci-host/q35.h"
#include "hw/pci/pcie_port.h"
#include "hw/core/qdev-properties.h"
#include "hw/i386/x86.h"
#include "hw/i386/pc.h"
#include "hw/i386/intel_txt.h"
#include "hw/dma/i8257.h"
#include "hw/core/sysbus.h"
#include "hw/i386/amd_iommu.h"
#include "monitor/qdev.h"
#include "qom/compat-properties.h"
#include "hw/i386/intel_iommu.h"
#include "hw/vfio/types.h"
#include "hw/virtio/virtio-iommu.h"
#include "hw/display/ramfb.h"
#include "hw/ide/pci.h"
#include "hw/ide/ahci-pci.h"
#include "hw/intc/ioapic.h"
#include "hw/southbridge/ich9.h"
#include "hw/usb/usb.h"
#include "hw/usb/hcd-uhci.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qom/compat-properties.h"
#include "system/numa.h"
#include "system/tpm_backend.h"
#include "hw/hyperv/vmbus-bridge.h"
#include "hw/mem/nvdimm.h"
#include "hw/uefi/var-service-api.h"
#include "hw/i386/acpi-build.h"
#include "hw/i386/amd_drtm.h"
#include "target/i386/cpu.h"

#ifdef CONFIG_TPM
static bool pc_q35_txt_dma_blocked(void *opaque, hwaddr addr, size_t len)
{
    return intel_txt_dpr_blocks(INTEL_TXT(opaque), addr, len);
}
#endif

/* ICH9 AHCI has 6 ports */
#define MAX_SATA_PORTS     6

static GlobalProperty pc_q35_compat_defaults[] = {
    { TYPE_VIRTIO_IOMMU_PCI, "aw-bits", "39" },
    { TYPE_RAMFB_DEVICE, "use-legacy-x86-rom", "true" },
    { TYPE_VFIO_PCI_NOHOTPLUG, "use-legacy-x86-rom", "true" },
};
static const size_t pc_q35_compat_defaults_len =
    G_N_ELEMENTS(pc_q35_compat_defaults);

struct ehci_companions {
    const char *name;
    int func;
    int port;
};

static const struct ehci_companions ich9_1d[] = {
    { .name = TYPE_ICH9_USB_UHCI(1), .func = 0, .port = 0 },
    { .name = TYPE_ICH9_USB_UHCI(2), .func = 1, .port = 2 },
    { .name = TYPE_ICH9_USB_UHCI(3), .func = 2, .port = 4 },
};

static const struct ehci_companions ich9_1a[] = {
    { .name = TYPE_ICH9_USB_UHCI(4), .func = 0, .port = 0 },
    { .name = TYPE_ICH9_USB_UHCI(5), .func = 1, .port = 2 },
    { .name = TYPE_ICH9_USB_UHCI(6), .func = 2, .port = 4 },
};

static int ehci_create_ich9_with_companions(PCIBus *bus, int slot)
{
    const struct ehci_companions *comp;
    PCIDevice *ehci, *uhci;
    BusState *usbbus;
    const char *name;
    int i;

    switch (slot) {
    case 0x1d:
        name = "ich9-usb-ehci1";
        comp = ich9_1d;
        break;
    case 0x1a:
        name = "ich9-usb-ehci2";
        comp = ich9_1a;
        break;
    default:
        return -1;
    }

    ehci = pci_new_multifunction(PCI_DEVFN(slot, 7), name);
    pci_realize_and_unref(ehci, bus, &error_fatal);
    usbbus = QLIST_FIRST(&ehci->qdev.child_bus);

    for (i = 0; i < 3; i++) {
        uhci = pci_new_multifunction(PCI_DEVFN(slot, comp[i].func),
                                     comp[i].name);
        qdev_prop_set_string(&uhci->qdev, "masterbus", usbbus->name);
        qdev_prop_set_uint32(&uhci->qdev, "firstport", comp[i].port);
        pci_realize_and_unref(uhci, bus, &error_fatal);
    }
    return 0;
}

/* MSR_AMD64_MMIO_CONF_BASE maps MMCONFIG the way PCIEXBAR does */
static void pc_q35_mmio_conf_base(Notifier *n, void *data)
{
    Q35PCIHost *phb = container_of(n, Q35PCIHost, mmio_conf_notifier);
    X86MmioConfBase *conf = data;

    mch_mmcfg_msr_update(&phb->mch, conf->enable, conf->base, conf->size);
}

/*
 * The devices an AMD dynamic launch needs, as amd-drtm=on creates them:
 * the launch record, the northbridge SKL releases SL_DEV through, and an
 * IOMMU at 00:00.2 that firmware left enabled. Each works standalone too.
 */
static void pc_q35_amd_drtm_init(PCMachineState *pcms)
{
    PCIDevice *iommu_pci;
    DeviceState *iommu;

    sysbus_create_simple(TYPE_AMD_DRTM_PLATFORM, -1, NULL);
    pci_create_simple(pcms->pcibus, AMD_NB_DEVFN, TYPE_AMD_NB);

    iommu_pci = pci_new(PCI_DEVFN(0, 2), TYPE_AMD_IOMMU_PCI);
    qdev_set_id(DEVICE(iommu_pci), g_strdup("amd-drtm-iommu"), &error_fatal);
    pci_realize_and_unref(iommu_pci, pcms->pcibus, &error_fatal);

    iommu = qdev_new(TYPE_AMD_IOMMU_DEVICE);
    qdev_prop_set_string(iommu, "pci-id", "amd-drtm-iommu");
    qdev_prop_set_bit(iommu, "firmware-enabled", true);
    /*
     * Translate rather than pass DMA through: an OS that builds a
     * translated domain for its disk, as Linux does, gets nothing back
     * from it otherwise.
     */
    qdev_prop_set_bit(iommu, "dma-remap", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(iommu), &error_fatal);
}

/* PC hardware initialisation */
static void pc_q35_init(MachineState *machine)
{
    PCMachineState *pcms = PC_MACHINE(machine);
    PCMachineClass *pcmc = PC_MACHINE_GET_CLASS(pcms);
    X86MachineState *x86ms = X86_MACHINE(machine);
    Object *phb;
    PCIDevice *lpc;
    DeviceState *lpc_dev;
    MemoryRegion *system_memory = get_system_memory();
    MemoryRegion *system_io = get_system_io();
    MemoryRegion *pci_memory = g_new(MemoryRegion, 1);
    GSIState *gsi_state;
    ISABus *isa_bus;
    int i;
    ram_addr_t lowmem;
    DriveInfo *hd[MAX_SATA_PORTS];
    MachineClass *mc = MACHINE_GET_CLASS(machine);
    bool acpi_pcihp;
    bool keep_pci_slot_hpc;
    uint64_t pci_hole64_size = 0;

    assert(pcmc->pci_enabled);

    if (pcms->txt_enabled && pcms->default_bus_bypass_iommu) {
        error_report("txt=on cannot protect DPR when the PCI root bus "
                     "bypasses the IOMMU");
        exit(1);
    }
    if (pcms->txt_vmx_compat &&
        (!pcms->txt_enabled || machine->smp.max_cpus != 1)) {
        error_report("txt-vmx-compat=on requires txt=on and exactly "
                     "one possible vCPU");
        exit(1);
    }
    if (pcms->txt_firmware && !pcms->txt_enabled) {
        error_report("txt-firmware=on requires txt=on");
        exit(1);
    }
    if (pcms->txt_enabled && pcms->amd_drtm_enabled) {
        error_report("txt=on and amd-drtm=on cannot be combined");
        exit(1);
    }

    /* Check whether RAM fits below 4G (leaving 1/2 GByte for IO memory
     * and 256 Mbytes for PCI Express Enhanced Configuration Access Mapping
     * also known as MMCFG).
     * If it doesn't, we need to split it in chunks below and above 4G.
     * In any case, try to make sure that guest addresses aligned at
     * 1G boundaries get mapped to host addresses aligned at 1G boundaries.
     */
    if (machine->ram_size >= 0xb0000000) {
        lowmem = 0x80000000;
    } else {
        lowmem = 0xb0000000;
    }

    /* Handle the machine opt max-ram-below-4g.  It is basically doing
     * min(qemu limit, user limit).
     */
    if (!pcms->max_ram_below_4g) {
        pcms->max_ram_below_4g = 4 * GiB;
    }
    if (lowmem > pcms->max_ram_below_4g) {
        lowmem = pcms->max_ram_below_4g;
        if (machine->ram_size - lowmem > lowmem &&
            lowmem & (1 * GiB - 1)) {
            warn_report("There is possibly poor performance as the ram size "
                        " (0x%" PRIx64 ") is more then twice the size of"
                        " max-ram-below-4g (%"PRIu64") and"
                        " max-ram-below-4g is not a multiple of 1G.",
                        (uint64_t)machine->ram_size, pcms->max_ram_below_4g);
        }
    }

    if (machine->ram_size >= lowmem) {
        x86ms->above_4g_mem_size = machine->ram_size - lowmem;
        x86ms->below_4g_mem_size = lowmem;
    } else {
        x86ms->above_4g_mem_size = 0;
        x86ms->below_4g_mem_size = machine->ram_size;
    }
    pc_machine_init_sgx_epc(pcms);
    if (pcms->amd_drtm_enabled) {
        object_register_sugar_prop(TYPE_X86_CPU, "skinit", "on", true);
    }
    x86_cpus_init(x86ms, pcmc->default_cpu_version);

    if (kvm_enabled()) {
        kvmclock_create(pcmc->kvmclock_create_always);
    }

    /* create pci host bus */
    phb = OBJECT(qdev_new(TYPE_Q35_HOST_DEVICE));

    pci_hole64_size = object_property_get_uint(phb,
                                               PCI_HOST_PROP_PCI_HOLE64_SIZE,
                                               &error_abort);

    if (pcms->txt_firmware) {
        Object *mch = object_resolve_path_component(phb, "mch");
        uint64_t tseg = object_property_get_uint(mch, "extended-tseg-mbytes",
                                                 &error_abort) * MiB;

        /* Firmware picks the TSEG size, 8 MiB is the largest fixed one */
        pcms->txt_dpr_base = intel_txt_fw_dpr_base(x86ms->below_4g_mem_size,
                                                   MAX(tseg, 8 * MiB),
                                                   &error_fatal);
    }

    /* allocate ram and load rom/bios */
    memory_region_init(pci_memory, NULL, "pci", UINT64_MAX);
    pc_memory_init(pcms, system_memory, pci_memory, pci_hole64_size);

    object_property_add_child(OBJECT(machine), "q35", phb);
    object_property_set_link(phb, PCI_HOST_PROP_RAM_MEM,
                             OBJECT(machine->ram), NULL);
    object_property_set_link(phb, PCI_HOST_PROP_PCI_MEM,
                             OBJECT(pci_memory), NULL);
    object_property_set_link(phb, PCI_HOST_PROP_SYSTEM_MEM,
                             OBJECT(system_memory), NULL);
    object_property_set_link(phb, PCI_HOST_PROP_IO_MEM,
                             OBJECT(system_io), NULL);
    object_property_set_int(phb, PCI_HOST_BELOW_4G_MEM_SIZE,
                            x86ms->below_4g_mem_size, NULL);
    object_property_set_int(phb, PCI_HOST_ABOVE_4G_MEM_SIZE,
                            x86ms->above_4g_mem_size, NULL);
    object_property_set_bool(phb, PCI_HOST_BYPASS_IOMMU,
                             pcms->default_bus_bypass_iommu, NULL);
    object_property_set_bool(phb, PCI_HOST_PROP_SMM_RANGES,
                             x86_machine_is_smm_enabled(x86ms), NULL);
    if (pcms->amd_drtm_enabled) {
        object_property_set_bool(phb, "mch-multifunction", true, &error_abort);
        object_property_set_bool(phb, PCI_HOST_CF8_EXTENDED_CONFIG, true,
                                 &error_abort);
        object_property_set_bool(OBJECT(&Q35_HOST_DEVICE(phb)->mch), "smn",
                                 true, &error_abort);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(phb), &error_fatal);
    Q35_HOST_DEVICE(phb)->mmio_conf_notifier.notify = pc_q35_mmio_conf_base;
    x86_cpu_mmio_conf_base_notifier_add(
        &Q35_HOST_DEVICE(phb)->mmio_conf_notifier);

    /* pci */
    pcms->pcibus = PCI_BUS(qdev_get_child_bus(DEVICE(phb), "pcie.0"));

    /* irq lines */
    gsi_state = pc_gsi_create(&x86ms->gsi, true);

    /* create ISA bus */
    lpc = pci_new_multifunction(PCI_DEVFN(ICH9_LPC_DEV, ICH9_LPC_FUNC),
                                TYPE_ICH9_LPC_DEVICE);
    lpc_dev = DEVICE(lpc);
    qdev_prop_set_bit(lpc_dev, "smm-enabled",
                      x86_machine_is_smm_enabled(x86ms));
    for (i = 0; i < IOAPIC_NUM_PINS; i++) {
        qdev_connect_gpio_out_named(lpc_dev, ICH9_GPIO_GSI, i, x86ms->gsi[i]);
    }
    pci_realize_and_unref(lpc, pcms->pcibus, &error_fatal);

    x86ms->rtc = ISA_DEVICE(object_resolve_path_component(OBJECT(lpc), "rtc"));

    object_property_add_link(OBJECT(machine), PC_MACHINE_ACPI_DEVICE_PROP,
                             TYPE_HOTPLUG_HANDLER,
                             (Object **)&x86ms->acpi_dev,
                             object_property_allow_set_link,
                             OBJ_PROP_LINK_STRONG);
    object_property_set_link(OBJECT(machine), PC_MACHINE_ACPI_DEVICE_PROP,
                             OBJECT(lpc), &error_abort);

    acpi_pcihp = object_property_get_bool(OBJECT(lpc),
                                          ACPI_PM_PROP_ACPI_PCIHP_BRIDGE,
                                          NULL);

    keep_pci_slot_hpc = object_property_get_bool(OBJECT(lpc),
                                                 "x-keep-pci-slot-hpc",
                                                 NULL);

    if (!keep_pci_slot_hpc && acpi_pcihp) {
        object_register_sugar_prop(TYPE_PCIE_SLOT,
                                   "x-do-not-expose-native-hotplug-cap",
                                   "true", true);
    }

    isa_bus = ISA_BUS(qdev_get_child_bus(lpc_dev, "isa.0"));

    if (x86ms->pic == ON_OFF_AUTO_ON || x86ms->pic == ON_OFF_AUTO_AUTO) {
        pc_i8259_create(isa_bus, gsi_state->i8259_irq);
    }

    ioapic_init_gsi(gsi_state, OBJECT(phb));

    if (tcg_enabled()) {
        x86_register_ferr_irq(x86ms->gsi[13]);
    }

    /* init basic PC hardware */
    pc_basic_device_init(pcms, isa_bus, x86ms->gsi, x86ms->rtc, !mc->no_floppy,
                         0xff0104);

    if (pcms->sata_enabled) {
        PCIDevice *pdev;
        AHCIPCIState *ich9;

        /* ahci and SATA device, for q35 1 ahci controller is built-in */
        pdev = pci_create_simple_multifunction(pcms->pcibus,
                                               PCI_DEVFN(ICH9_SATA1_DEV,
                                                         ICH9_SATA1_FUNC),
                                               "ich9-ahci");
        ich9 = ICH9_AHCI(pdev);
        pcms->idebus[0] = qdev_get_child_bus(DEVICE(pdev), "ide.0");
        pcms->idebus[1] = qdev_get_child_bus(DEVICE(pdev), "ide.1");
        g_assert(MAX_SATA_PORTS == ich9->ahci.ports);
        ide_drive_get(hd, ich9->ahci.ports);
        ahci_ide_create_devs(&ich9->ahci, hd);
    }

    if (machine_usb(machine)) {
        /* Should we create 6 UHCI according to ich9 spec? */
        ehci_create_ich9_with_companions(pcms->pcibus, 0x1d);
    }

    if (pcms->smbus_enabled) {
        PCIDevice *smb;

        /* TODO: Populate SPD eeprom data.  */
        smb = pci_create_simple_multifunction(pcms->pcibus,
                                              PCI_DEVFN(ICH9_SMB_DEV,
                                                        ICH9_SMB_FUNC),
                                              TYPE_ICH9_SMB_DEVICE);
        pcms->smbus = I2C_BUS(qdev_get_child_bus(DEVICE(smb), "i2c"));

        smbus_eeprom_init(pcms->smbus, 8, NULL, 0);
    }

    if (pcms->txt_enabled) {
        /*
         * GETSEC/SMX is emulated in TCG only; the KVM backend has no
         * SMX support, so reject txt=on up front (x86_machine_is_smm_enabled
         * uses the same TCG-vs-KVM gating for smm).
         */
        if (kvm_enabled()) {
            error_report("-machine txt=on is supported only with TCG; "
                         "the KVM backend cannot emulate GETSEC/SMX");
            exit(1);
        }

#ifdef CONFIG_TPM
        /*
         * Intel TXT requires a TPM for the DRTM measurements; the
         * TPM decode area itself is the standard tpm-tis device the
         * user adds with -device tpm-tis (0xFED40000), which the TXT
         * flow reuses for locality-3/4 access.  See
         * docs/specs/intel-txt.rst.
         */
        if (!qemu_find_tpm_be_any()) {
            error_report("txt=on requires a TPM backend: "
                         "add -tpmdev emulator,... and "
                         "-device tpm-tis,tpmdev=...");
            exit(1);
        }

        {
            DeviceState *txt = qdev_new(TYPE_INTEL_TXT);
            CPUState *cs;

            qdev_prop_set_uint64(txt, "firmware-dpr-base",
                                 pcms->txt_dpr_base);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(txt), &error_fatal);

            /* The Q35 ISA DMA controller bypasses the PCI VT-d path. */
            i8257_dma_set_filter(isa_bus, pc_q35_txt_dma_blocked, txt);

            /*
             * Give every vCPU a pointer to the chipset device so that
             * the GETSEC helper can report chipset presence.
             */
            CPU_FOREACH(cs) {
                X86CPU *cpu = X86_CPU(cs);

                cpu->txt_state = INTEL_TXT(txt);
                if (pcms->txt_vmx_compat) {
                    if (!(cpu->env.features[FEAT_1_ECX] & CPUID_EXT_SMX)) {
                        error_report("txt-vmx-compat=on requires a CPU "
                                     "with SMX");
                        exit(1);
                    }
                    /*
                     * A single-vCPU tboot checks VMX capability before
                     * GETSEC[SENTER], but never executes AP VMX code.  TCG
                     * does not implement VMX instructions: opt in to the
                     * CPUID bit for that narrow integration run only.
                     * Do not add VMX to TCG_EXT_FEATURES globally.
                     */
                    cpu->env.features[FEAT_1_ECX] |= CPUID_EXT_VMX;
                }
            }
            if (pcms->txt_vmx_compat) {
                warn_report("txt-vmx-compat advertises VMX without VMX "
                            "instruction support; use only for single-vCPU "
                            "TXT bring-up");
            }
        }
#else
        error_report("txt=on requires TPM support, which is not "
                     "built into this QEMU binary");
        exit(1);
#endif
    }

    /* the rest devices to which pci devfn is automatically assigned */
    pc_vga_init(isa_bus, pcms->pcibus);
    pc_nic_init(pcmc, isa_bus, pcms->pcibus);

    if (machine->nvdimms_state->is_enabled) {
        nvdimm_init_acpi_state(machine->nvdimms_state, system_io,
                               x86_nvdimm_acpi_dsmio,
                               x86ms->fw_cfg, OBJECT(pcms));
    }

    if (pcms->amd_drtm_enabled) {
        pc_q35_amd_drtm_init(pcms);
    }
}

static bool pc_q35_machine_get_txt(Object *o, Error **errp)
{
    PCMachineState *pcms = PC_MACHINE(o);
    return pcms->txt_enabled;
}

static void pc_q35_machine_set_txt(Object *o, bool value, Error **errp)
{
    PCMachineState *pcms = PC_MACHINE(o);
    pcms->txt_enabled = value;
}

static bool pc_q35_machine_get_txt_vmx_compat(Object *o, Error **errp)
{
    return PC_MACHINE(o)->txt_vmx_compat;
}

static void pc_q35_machine_set_txt_vmx_compat(Object *o, bool value,
                                               Error **errp)
{
    PC_MACHINE(o)->txt_vmx_compat = value;
}

static bool pc_q35_machine_get_txt_firmware(Object *o, Error **errp)
{
    return PC_MACHINE(o)->txt_firmware;
}

static void pc_q35_machine_set_txt_firmware(Object *o, bool value,
                                             Error **errp)
{
    PC_MACHINE(o)->txt_firmware = value;
}

static bool pc_q35_machine_get_e820_gap_above_4g(Object *o, Error **errp)
{
    return PC_MACHINE(o)->e820_gap_above_4g;
}

static void pc_q35_machine_set_e820_gap_above_4g(Object *o, bool value,
                                                 Error **errp)
{
    PC_MACHINE(o)->e820_gap_above_4g = value;
}

static bool pc_q35_machine_get_wdat(Object *o, Error **errp)
{
    PCMachineState *pcms = PC_MACHINE(o);
    return pcms->wdat_enabled;
}

static void pc_q35_machine_set_wdat(Object *o, bool value, Error **errp)
{
    PCMachineState *pcms = PC_MACHINE(o);
    pcms->wdat_enabled = value;
}

static bool pc_q35_machine_get_amd_drtm(Object *o, Error **errp)
{
    PCMachineState *pcms = PC_MACHINE(o);
    return pcms->amd_drtm_enabled;
}

static void pc_q35_machine_set_amd_drtm(Object *o, bool value, Error **errp)
{
    PCMachineState *pcms = PC_MACHINE(o);
    pcms->amd_drtm_enabled = value;
}

#define DEFINE_Q35_MACHINE(major, minor) \
    DEFINE_PC_VER_MACHINE(pc_q35, "pc-q35", pc_q35_init, false, NULL, major, minor);

#define DEFINE_Q35_MACHINE_AS_LATEST(major, minor) \
    DEFINE_PC_VER_MACHINE(pc_q35, "pc-q35", pc_q35_init, false, "q35", major, minor);

#define DEFINE_Q35_MACHINE_BUGFIX(major, minor, micro) \
    DEFINE_PC_VER_MACHINE(pc_q35, "pc-q35", pc_q35_init, false, NULL, major, minor, micro);

static void pc_q35_machine_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);
    ObjectClass *oc = OBJECT_CLASS(m);
    pcmc->pci_root_uid = 0;
    pcmc->default_cpu_version = 1;

    m->family = "pc_q35";
    m->desc = "Standard PC (Q35 + ICH9, 2009)";
    m->units_per_default_bus = 1;
    m->default_machine_opts = "firmware=bios-256k.bin";
    m->default_display = "std";
    m->default_nic = "e1000e";
    m->default_kernel_irqchip_split = false;
    m->no_floppy = 1;
    m->max_cpus = 4096;
    m->no_parallel = !module_object_class_by_name(TYPE_ISA_PARALLEL);
    machine_class_allow_dynamic_sysbus_dev(m, TYPE_AMD_IOMMU_DEVICE);
    machine_class_allow_dynamic_sysbus_dev(m, TYPE_INTEL_IOMMU_DEVICE);
    machine_class_allow_dynamic_sysbus_dev(m, TYPE_RAMFB_DEVICE);
    machine_class_allow_dynamic_sysbus_dev(m, TYPE_VMBUS_BRIDGE);
    machine_class_allow_dynamic_sysbus_dev(m, TYPE_UEFI_VARS_X64);
    machine_class_allow_dynamic_sysbus_dev(m, TYPE_AMD_DRTM_PLATFORM);
    object_class_property_add_bool(oc, "wdat",
        pc_q35_machine_get_wdat, pc_q35_machine_set_wdat);
    object_class_property_set_description(oc, "wdat",
        "Enable WDAT watchdog support. Default: off");
    object_class_property_add_bool(oc, "txt",
        pc_q35_machine_get_txt, pc_q35_machine_set_txt);
    object_class_property_set_description(oc, "txt",
        "Enable Intel TXT (Trusted Execution Technology) support. "
        "Default: off");
    object_class_property_add_bool(oc, "txt-vmx-compat",
        pc_q35_machine_get_txt_vmx_compat,
        pc_q35_machine_set_txt_vmx_compat);
    object_class_property_set_description(oc, "txt-vmx-compat",
        "Advertise VMX for single-vCPU TXT integration only; VMX "
        "instructions are not implemented by TCG. Default: off");
    object_class_property_add_bool(oc, "txt-firmware",
        pc_q35_machine_get_txt_firmware,
        pc_q35_machine_set_txt_firmware);
    object_class_property_set_description(oc, "txt-firmware",
        "Set the platform up as TXT firmware would on every reset: lock "
        "IA32_FEATURE_CONTROL with SENTER enabled, reserve and lock a "
        "DPR, fill the TXT heap's BIOS data and place a SINIT ACM, which "
        "QEMU makes and does not sign. Needs txt=on. Default: off");
    object_class_property_add_bool(oc, "e820-gap-above-4g",
        pc_q35_machine_get_e820_gap_above_4g,
        pc_q35_machine_set_e820_gap_above_4g);
    object_class_property_set_description(oc, "e820-gap-above-4g",
        "Leave the first page above 4 GiB out of the e820 table, as the "
        "memory map of some firmware does. The RAM stays. Needs more than "
        "a page of RAM at 4 GiB. Default: off");

    object_class_property_add_bool(oc, "amd-drtm",
        pc_q35_machine_get_amd_drtm, pc_q35_machine_set_amd_drtm);
    object_class_property_set_description(oc, "amd-drtm",
        "Add what an AMD dynamic launch needs: the skinit feature, the "
        "amd-drtm-platform, amd-nb at 00:18.0, an enabled amd-iommu at "
        "00:00.2, the AMD routes to their registers and the SMN pair "
        "that finds an amd-psp. Default: off");

    compat_props_add(m->compat_props,
                     pc_q35_compat_defaults, pc_q35_compat_defaults_len);
}

static void pc_q35_machine_11_2_options(MachineClass *m)
{
    pc_q35_machine_options(m);
}

DEFINE_Q35_MACHINE_AS_LATEST(11, 2);

static void pc_q35_machine_11_1_options(MachineClass *m)
{
    pc_q35_machine_11_2_options(m);
    compat_props_add(m->compat_props, hw_compat_11_1, hw_compat_11_1_len);
    compat_props_add(m->compat_props, pc_compat_11_1, pc_compat_11_1_len);
}

DEFINE_Q35_MACHINE(11, 1);

static void pc_q35_machine_11_0_options(MachineClass *m)
{
    pc_q35_machine_11_1_options(m);
    compat_props_add(m->compat_props, hw_compat_11_0, hw_compat_11_0_len);
    compat_props_add(m->compat_props, pc_compat_11_0, pc_compat_11_0_len);
}

DEFINE_Q35_MACHINE(11, 0);

static void pc_q35_machine_10_2_options(MachineClass *m)
{
    pc_q35_machine_11_0_options(m);
    compat_props_add(m->compat_props, hw_compat_10_2, hw_compat_10_2_len);
    compat_props_add(m->compat_props, pc_compat_10_2, pc_compat_10_2_len);
}

DEFINE_Q35_MACHINE(10, 2);

static void pc_q35_machine_10_1_options(MachineClass *m)
{
    pc_q35_machine_10_2_options(m);
    m->smbios_memory_device_size = 2047 * TiB;
    compat_props_add(m->compat_props, hw_compat_10_1, hw_compat_10_1_len);
    compat_props_add(m->compat_props, pc_compat_10_1, pc_compat_10_1_len);
}

DEFINE_Q35_MACHINE(10, 1);

static void pc_q35_machine_10_0_options(MachineClass *m)
{
    pc_q35_machine_10_1_options(m);
    compat_props_add(m->compat_props, hw_compat_10_0, hw_compat_10_0_len);
    compat_props_add(m->compat_props, pc_compat_10_0, pc_compat_10_0_len);
}

DEFINE_Q35_MACHINE(10, 0);

static void pc_q35_machine_9_2_options(MachineClass *m)
{
    pc_q35_machine_10_0_options(m);
    compat_props_add(m->compat_props, hw_compat_9_2, hw_compat_9_2_len);
    compat_props_add(m->compat_props, pc_compat_9_2, pc_compat_9_2_len);
}

DEFINE_Q35_MACHINE(9, 2);

static void pc_q35_machine_9_1_options(MachineClass *m)
{
    pc_q35_machine_9_2_options(m);
    compat_props_add(m->compat_props, hw_compat_9_1, hw_compat_9_1_len);
    compat_props_add(m->compat_props, pc_compat_9_1, pc_compat_9_1_len);
}

DEFINE_Q35_MACHINE(9, 1);

static void pc_q35_machine_9_0_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);
    pc_q35_machine_9_1_options(m);
    m->smbios_memory_device_size = 16 * GiB;
    compat_props_add(m->compat_props, hw_compat_9_0, hw_compat_9_0_len);
    compat_props_add(m->compat_props, pc_compat_9_0, pc_compat_9_0_len);
    pcmc->isa_bios_alias = false;
}

DEFINE_Q35_MACHINE(9, 0);

static void pc_q35_machine_8_2_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);
    pc_q35_machine_9_0_options(m);
    m->max_cpus = 1024;
    compat_props_add(m->compat_props, hw_compat_8_2, hw_compat_8_2_len);
    compat_props_add(m->compat_props, pc_compat_8_2, pc_compat_8_2_len);
    /* For pc-q35-8.2 and 8.1, use SMBIOS 3.X by default */
    pcmc->default_smbios_ep_type = SMBIOS_ENTRY_POINT_TYPE_64;
}

DEFINE_Q35_MACHINE(8, 2);

static void pc_q35_machine_8_1_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);
    pc_q35_machine_8_2_options(m);
    pcmc->broken_32bit_mem_addr_check = true;
    compat_props_add(m->compat_props, hw_compat_8_1, hw_compat_8_1_len);
    compat_props_add(m->compat_props, pc_compat_8_1, pc_compat_8_1_len);
}

DEFINE_Q35_MACHINE(8, 1);

static void pc_q35_machine_8_0_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);

    pc_q35_machine_8_1_options(m);
    compat_props_add(m->compat_props, hw_compat_8_0, hw_compat_8_0_len);
    compat_props_add(m->compat_props, pc_compat_8_0, pc_compat_8_0_len);

    /* For pc-q35-8.0 and older, use SMBIOS 2.8 by default */
    pcmc->default_smbios_ep_type = SMBIOS_ENTRY_POINT_TYPE_32;
    m->max_cpus = 288;
}

DEFINE_Q35_MACHINE(8, 0);

static void pc_q35_machine_7_2_options(MachineClass *m)
{
    pc_q35_machine_8_0_options(m);
    compat_props_add(m->compat_props, hw_compat_7_2, hw_compat_7_2_len);
    compat_props_add(m->compat_props, pc_compat_7_2, pc_compat_7_2_len);
}

DEFINE_Q35_MACHINE(7, 2);

static void pc_q35_machine_7_1_options(MachineClass *m)
{
    pc_q35_machine_7_2_options(m);
    compat_props_add(m->compat_props, hw_compat_7_1, hw_compat_7_1_len);
    compat_props_add(m->compat_props, pc_compat_7_1, pc_compat_7_1_len);
}

DEFINE_Q35_MACHINE(7, 1);

static void pc_q35_machine_7_0_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);
    pc_q35_machine_7_1_options(m);
    pcmc->enforce_amd_1tb_hole = false;
    compat_props_add(m->compat_props, hw_compat_7_0, hw_compat_7_0_len);
    compat_props_add(m->compat_props, pc_compat_7_0, pc_compat_7_0_len);
}

DEFINE_Q35_MACHINE(7, 0);

static void pc_q35_machine_6_2_options(MachineClass *m)
{
    pc_q35_machine_7_0_options(m);
    compat_props_add(m->compat_props, hw_compat_6_2, hw_compat_6_2_len);
    compat_props_add(m->compat_props, pc_compat_6_2, pc_compat_6_2_len);
}

DEFINE_Q35_MACHINE(6, 2);

static void pc_q35_machine_6_1_options(MachineClass *m)
{
    pc_q35_machine_6_2_options(m);
    compat_props_add(m->compat_props, hw_compat_6_1, hw_compat_6_1_len);
    compat_props_add(m->compat_props, pc_compat_6_1, pc_compat_6_1_len);
    m->smp_props.prefer_sockets = true;
}

DEFINE_Q35_MACHINE(6, 1);

static void pc_q35_machine_6_0_options(MachineClass *m)
{
    pc_q35_machine_6_1_options(m);
    compat_props_add(m->compat_props, hw_compat_6_0, hw_compat_6_0_len);
    compat_props_add(m->compat_props, pc_compat_6_0, pc_compat_6_0_len);
}

DEFINE_Q35_MACHINE(6, 0);

static void pc_q35_machine_5_2_options(MachineClass *m)
{
    pc_q35_machine_6_0_options(m);
    compat_props_add(m->compat_props, hw_compat_5_2, hw_compat_5_2_len);
    compat_props_add(m->compat_props, pc_compat_5_2, pc_compat_5_2_len);
}

DEFINE_Q35_MACHINE(5, 2);

static void pc_q35_machine_5_1_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);

    pc_q35_machine_5_2_options(m);
    compat_props_add(m->compat_props, hw_compat_5_1, hw_compat_5_1_len);
    compat_props_add(m->compat_props, pc_compat_5_1, pc_compat_5_1_len);
    pcmc->kvmclock_create_always = false;
    pcmc->pci_root_uid = 1;
}

DEFINE_Q35_MACHINE(5, 1);

static void pc_q35_machine_5_0_options(MachineClass *m)
{
    pc_q35_machine_5_1_options(m);
    m->numa_mem_supported = true;
    compat_props_add(m->compat_props, hw_compat_5_0, hw_compat_5_0_len);
    compat_props_add(m->compat_props, pc_compat_5_0, pc_compat_5_0_len);
    m->auto_enable_numa_with_memdev = false;
}

DEFINE_Q35_MACHINE(5, 0);

static void pc_q35_machine_4_2_options(MachineClass *m)
{
    pc_q35_machine_5_0_options(m);
    compat_props_add(m->compat_props, hw_compat_4_2, hw_compat_4_2_len);
    compat_props_add(m->compat_props, pc_compat_4_2, pc_compat_4_2_len);
}

DEFINE_Q35_MACHINE(4, 2);

static void pc_q35_machine_4_1_options(MachineClass *m)
{
    pc_q35_machine_4_2_options(m);
    compat_props_add(m->compat_props, hw_compat_4_1, hw_compat_4_1_len);
    compat_props_add(m->compat_props, pc_compat_4_1, pc_compat_4_1_len);
}

DEFINE_Q35_MACHINE(4, 1);
