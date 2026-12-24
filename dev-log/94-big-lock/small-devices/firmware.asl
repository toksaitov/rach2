/* firmware.asl: a battery whose _BST takes some 2 ms and holds ACPICA's
 * interpreter meanwhile, as Stall does. */
DefinitionBlock ("", "SSDT", 2, "RACH2", "SLOWBAT", 1)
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
            Method (_BST, 0, Serialized)
            {
                Local0 = 20
                While (Local0) { Stall (100) Local0-- }
                READ++
                Return (Package () {1, 1000, READ, 12000})
            }
        }
    }
}
