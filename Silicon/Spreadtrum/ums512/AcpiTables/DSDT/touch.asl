// Himax HX83102E SPI touchscreen on UMS512 SPI2 (CS0, reset AP GPIO145).
// The Windows function driver gta8himax.sys (ACPI\GTA8001) drives the
// controller in PIO mode and exposes a VHF virtual HID multi-touch screen.
Device (HXTS)
{
    Name (_HID, "GTA8001")
    Name (_UID, Zero)

    Method (_STA, 0, NotSerialized)
    {
        Return (0x0F)
    }
}
