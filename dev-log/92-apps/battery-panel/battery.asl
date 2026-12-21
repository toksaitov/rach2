/* A battery at 75% of its last full charge, charging, whose full charge is
 * 80% of its design, and an AC adapter that is online: the proof of the
 * panel's battery on the reference. */
DefinitionBlock ("", "SSDT", 2, "RACH2", "RBATTEST", 0x00000001)
{
    Device (\_SB.BAT0)
    {
        Name (_HID, EisaId ("PNP0C0A"))
        Name (_UID, 0x00)
        Method (_STA, 0, NotSerialized)
        {
            Return (0x1F)
        }

        Method (_BIF, 0, NotSerialized)
        {
            Return (Package (0x0D)
            {
                0x00, 50000, 40000, 0x01, 11100, 2500, 500, 100, 100,
                "TEST01", "1", "LION", "RACH2"
            })
        }

        Method (_BST, 0, NotSerialized)
        {
            Return (Package (0x04) { 0x02, 10000, 30000, 11500 })
        }
    }

    Device (\_SB.AC)
    {
        Name (_HID, "ACPI0003")
        Method (_PSR, 0, NotSerialized)
        {
            Return (0x01)
        }

        Method (_STA, 0, NotSerialized)
        {
            Return (0x0F)
        }
    }
}
