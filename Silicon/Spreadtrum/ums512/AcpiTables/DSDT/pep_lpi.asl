// UMS512 CPU topology, PSCI low-power idle states and CPPC performance control.
// DTS: PSCI 0.2 over SMC, 6x Cortex-A55 and 2x Cortex-A75.

// Platform-Wide OSPM Capabilities (ACPI 6.3 _OSC).  Acknowledge CPPC (bits 5
// and 6), OS-initiated LPI (bit 9) and Diverse Highest Performance (bit 12),
// which Windows 11 ARM64 requires before enabling per-CPU _CPC control.
Method (_OSC, 4, NotSerialized)
{
    CreateDWordField (Arg3, 0, CDW1)
    If (LEqual (Arg0, ToUUID ("0811B06E-4A27-44F9-8D60-3CBBC22E7B48")))
    {
        If (LNotEqual (Arg1, One))
        {
            Or (CDW1, 0x08, CDW1)
        }
        If (LGreaterEqual (Arg2, 2))
        {
            CreateDWordField (Arg3, 4, CDW2)
            Store (CDW2, Local0)
            And (CDW2, 0x1260, CDW2)
            If (LNotEqual (Local0, CDW2))
            {
                Or (CDW1, 0x10, CDW1)
            }
        }
        Return (Arg3)
    }
    Else
    {
        Or (CDW1, 0x04, CDW1)
        Return (Arg3)
    }
}

Device (SYSM)
{
    Name (_HID, "ACPI0010")
    Name (_UID, Zero)

    // CPPC performance scale = hardware DVFS work-index row (1..10 lit,
    // 1..6 big).  DesiredPerformance is written directly to the cluster
    // WORK_IDX MMIO register, whose low nibble selects the map-table row.
    // Optional registers are encoded as NULL Generic Address Structures.
    Name (A55C, Package ()
    {
        23, 3, 10, 10, 1, 1,
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0x20, 0, 0x322A8214, 3) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0x40, 0, 0x9FFE2000, 4) },
        ResourceTemplate () { Register (SystemMemory, 0x40, 0, 0x9FFE2008, 4) },
        ResourceTemplate () { Register (SystemMemory, 0x20, 0, 0x9FFE2010, 3) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        0,
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        10,
        614,
        2002
    })

    Name (A75C, Package ()
    {
        23, 3, 6, 6, 1, 1,
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0x20, 0, 0x322A8224, 3) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0x40, 0, 0x9FFE2020, 4) },
        ResourceTemplate () { Register (SystemMemory, 0x40, 0, 0x9FFE2028, 4) },
        ResourceTemplate () { Register (SystemMemory, 0x20, 0, 0x9FFE2030, 3) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        0,
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
        6,
        1228,
        2002
    })

    Device (CL00)
    {
        Name (_HID, "ACPI0010")
        Name (_UID, Zero)
        Device (CPU0) { Name (_HID, "ACPI0007") Name (_UID, Zero) Method (_LPI, 0, NotSerialized) { Return (A55L) } Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_CPC, 0, NotSerialized) { Return (A55C) } Name (_PSD, Package () { Package () { 5, 0, 0, 0xFE, 6 } }) }
        Device (CPU1) { Name (_HID, "ACPI0007") Name (_UID, One)  Method (_LPI, 0, NotSerialized) { Return (A55L) } Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_CPC, 0, NotSerialized) { Return (A55C) } Name (_PSD, Package () { Package () { 5, 0, 0, 0xFE, 6 } }) }
        Device (CPU2) { Name (_HID, "ACPI0007") Name (_UID, 2)    Method (_LPI, 0, NotSerialized) { Return (A55L) } Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_CPC, 0, NotSerialized) { Return (A55C) } Name (_PSD, Package () { Package () { 5, 0, 0, 0xFE, 6 } }) }
        Device (CPU3) { Name (_HID, "ACPI0007") Name (_UID, 3)    Method (_LPI, 0, NotSerialized) { Return (A55L) } Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_CPC, 0, NotSerialized) { Return (A55C) } Name (_PSD, Package () { Package () { 5, 0, 0, 0xFE, 6 } }) }
        Device (CPU4) { Name (_HID, "ACPI0007") Name (_UID, 4)    Method (_LPI, 0, NotSerialized) { Return (A55L) } Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_CPC, 0, NotSerialized) { Return (A55C) } Name (_PSD, Package () { Package () { 5, 0, 0, 0xFE, 6 } }) }
        Device (CPU5) { Name (_HID, "ACPI0007") Name (_UID, 5)    Method (_LPI, 0, NotSerialized) { Return (A55L) } Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_CPC, 0, NotSerialized) { Return (A55C) } Name (_PSD, Package () { Package () { 5, 0, 0, 0xFE, 6 } }) }
    }

    Device (CL01)
    {
        Name (_HID, "ACPI0010")
        Name (_UID, One)
        Device (CPU6) { Name (_HID, "ACPI0007") Name (_UID, 6) Method (_LPI, 0, NotSerialized) { Return (A75L) } Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_CPC, 0, NotSerialized) { Return (A75C) } Name (_PSD, Package () { Package () { 5, 0, 1, 0xFE, 2 } }) }
        Device (CPU7) { Name (_HID, "ACPI0007") Name (_UID, 7) Method (_LPI, 0, NotSerialized) { Return (A75L) } Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_CPC, 0, NotSerialized) { Return (A75C) } Name (_PSD, Package () { Package () { 5, 0, 1, 0xFE, 2 } }) }
    }

    // The FFixedHW address is the PSCI power-state parameter. 0xffffffff
    // selects WFI; 0x00010000 is the only power-down state in t610w.dts.
    Name (A55L, Package ()
    {
        Zero, Zero, 2,
        Package ()
        {
            Zero, Zero, Zero, Zero, Zero, Zero,
            ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0x00000000FFFFFFFF, 3) },
            ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
            ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
            "UMS512.A55.WFI"
        },
        Package ()
        {
            2500, 1500, Zero, One, Zero, Zero,
            ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0x0000000000010000, 3) },
            ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
            ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
            "UMS512.A55.PSCI-CORE-PD"
        }
    })

    Name (A75L, Package ()
    {
        Zero, Zero, 2,
        Package ()
        {
            Zero, Zero, Zero, Zero, Zero, Zero,
            ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0x00000000FFFFFFFF, 3) },
            ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
            ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
            "UMS512.A75.WFI"
        },
        Package ()
        {
            10000, 8000, Zero, One, Zero, Zero,
            ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0x0000000000010000, 3) },
            ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
            ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
            "UMS512.A75.PSCI-CORE-PD"
        }
    })

}
