/* battery.asl: an ACPI battery whose charge is the count of its readings. */
DefinitionBlock ("", "SSDT", 2, "RACH2", "BATTERY", 1)
{
    Scope (\_SB)
    {
        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, 1)
            Name (READ, 100000)
            Method (_STA) { Return (0x1F) }
            Method (_BIF) { Return (Package () {1, 5000000, 5000000, 1, 12000, 100, 50, 1, 1, "model", "1", "LION", "rach2"}) }
            Method (_BST, 0, Serialized) { READ++ Return (Package () {1, 1000, READ, 12000}) }
        }
    }
}
