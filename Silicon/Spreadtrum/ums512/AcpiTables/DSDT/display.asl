Device (DPU0)
{
    Name (_HID, "SPRD0014")
    Name (_UID, Zero)
    Name (_CCA, One)
    Method (_STA, 0, NotSerialized)
    {
        Return (0x0F)
    }
    Name (_CRS, ResourceTemplate ()
    {
        Memory32Fixed (ReadWrite, 0x20300000, 0x00001000)
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 0x3B }
    })
}

Device (GSP0)
{
    Name (_HID, "SPRD0015")
    Name (_UID, Zero)
    Name (_CCA, One)
    Method (_STA, 0, NotSerialized)
    {
        Return (0x0F)
    }
    Name (_CRS, ResourceTemplate ()
    {
        Memory32Fixed (ReadWrite, 0x20300000, 0x00002000)
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 0x3A }
    })
}

Device (DIOM)
{
    Name (_HID, "SPRD0016")
    Name (_UID, Zero)
    Name (_CCA, One)
    Method (_STA, 0, NotSerialized)
    {
        Return (0x0F)
    }
    Name (_CRS, ResourceTemplate ()
    {
        Memory32Fixed (ReadWrite, 0x20300000, 0x00000800)
        Memory32Fixed (ReadWrite, 0x20300800, 0x00000080)
    })
}

Device (DSI0)
{
    Name (_HID, "SPRD0017")
    Name (_UID, Zero)
    Name (_CCA, One)
    Method (_STA, 0, NotSerialized)
    {
        Return (0x0F)
    }
    Name (_CRS, ResourceTemplate ()
    {
        Memory32Fixed (ReadWrite, 0x20400000, 0x00001000)
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 0x3E, 0x3F }
    })
}

Device (DPHY)
{
    Name (_HID, "SPRD0018")
    Name (_UID, Zero)
    Name (_CCA, One)
    Method (_STA, 0, NotSerialized)
    {
        Return (0x0F)
    }
    Name (_CRS, ResourceTemplate ()
    {
        Memory32Fixed (ReadWrite, 0x20400000, 0x00001000)
    })
}

Device (FBR0)
{
    Name (_HID, "SPRD0019")
    Name (_UID, Zero)
    Method (_STA, 0, NotSerialized)
    {
        Return (0x0F)
    }
    Name (_CRS, ResourceTemplate ()
    {
        Memory32Fixed (ReadWrite, 0x9EB0C000, 0x0012D000)
    })
}

// Unisoc UMS512 (Tiger T618) Mali-G52 MP2 GPU / display adapter.
// Windows function driver gta8gpu.sys (ACPI\GTA8003) starts as a WDDM
// display-only driver (KMDOD) taking over the LK/UEFI framebuffer at
// 0x9E000000 (1200x1920 ARGB8888), and also owns the Mali-G52 MMIO,
// GPU APB clock/reset controller, AON/PMU APB registers and GPU IRQ.
Device (GPU0)
{
    Name (_HID, "GTA8003")
    Name (_UID, Zero)
    Name (_CCA, One)

    Method (_STA, 0, NotSerialized)
    {
        Return (0x0F)
    }

    Name (_CRS, ResourceTemplate ()
    {
        // Mali-G52 GPU registers
        Memory32Fixed (ReadWrite, 0x60000000, 0x00100000)
        // GPU APB clock/reset controller (sprd,ums512-gpu-clk)
        Memory32Fixed (ReadWrite, 0x60100000, 0x00003000)
        // AON APB syscon (GPU_EB clock gate)
        Memory32Fixed (ReadWrite, 0x327D0000, 0x00003000)
        // PMU APB syscon (GPU_TOP power domain)
        Memory32Fixed (ReadWrite, 0x327E0000, 0x00003000)
        // GPU job/MMU/gpu interrupt (GIC SPI 60)
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 0x3C }
    })
}
