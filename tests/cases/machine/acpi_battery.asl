/*
 * acpi_battery.asl: the SSDT that the acpi suite's battery case gives QEMU
 * with -acpitable (../machine.acpi.json), since QEMU has no battery: an AC
 * adapter and a battery as a laptop's firmware gives them, and methods that
 * /proc/acpi/call fires to unplug and plug the adapter, to wear the battery,
 * to take it out of its slot and put it back, and to drain it without a
 * Notify.
 * acpi_battery.aml beside it is this, compiled by the pinned ACPICA's iasl:
 *
 *     iasl -p acpi_battery acpi_battery.asl
 */
DefinitionBlock ("", "SSDT", 2, "RACH2", "RBATTEST", 0x00000001)
{
    /* The AC adapter, online while ACST is 1. */
    Device (\_SB.AC)
    {
        Name (_HID, "ACPI0003")
        Name (_PCL, Package (0x01) { \_SB })
        Name (ACST, One)

        Method (_PSR, 0, NotSerialized)
        {
            Return (ACST)
        }
    }

    /*
     * The battery, in its slot while bit 4 of BSTA is set, in mW and mWh:
     * worn from its design's 41440 to the full charge BFCC, and charging at
     * 5000 with 20000 left. BSTS, BRAT and BREM are _BST's state, rate and
     * remaining capacity. Each method fills its package in place and
     * returns it, as a laptop's firmware does.
     */
    Device (\_SB.BAT0)
    {
        Name (_HID, EisaId ("PNP0C0A"))
        Name (_UID, One)
        Name (_PCL, Package (0x01) { \_SB })
        Name (BSTA, 0x1F)
        Name (BFCC, 25000)
        Name (BSTS, 0x02)
        Name (BRAT, 5000)
        Name (BREM, 20000)

        /* _BIX of revision 1: the power unit 0, mW and mWh; the design
         * capacity; the last full charge; a rechargeable battery; the
         * design voltage in mV; the warning and low capacities; the cycle
         * count; the accuracy; six figures it does not know; the
         * granularities; the model, serial, type and maker; and no swap. */
        Name (PBIX, Package (0x15)
        {
            One, Zero, 41440, 25000, One, 10800, 2072, 414, 342, 95000,
            Ones, Ones, Ones, Ones, 100, 100,
            "L13L4A61", "1234", "LION", "SANYO", Zero
        })

        Name (PBST, Package (0x04) { Zero, Zero, Zero, 11100 })

        Method (_STA, 0, NotSerialized)
        {
            Return (BSTA)
        }

        Method (_BIX, 0, NotSerialized)
        {
            PBIX [0x03] = BFCC
            Return (PBIX)
        }

        Method (_BST, 0, NotSerialized)
        {
            PBST [Zero] = BSTS
            PBST [One] = BRAT
            PBST [0x02] = BREM
            Return (PBST)
        }
    }

    /* The adapter unplugged: the battery discharges at 10000 mW, and the
     * firmware notifies both. */
    Method (\RUNP, 0, NotSerialized)
    {
        \_SB.AC.ACST = Zero
        \_SB.BAT0.BSTS = One
        \_SB.BAT0.BRAT = 10000
        Notify (\_SB.AC, 0x80)
        Notify (\_SB.BAT0, 0x80)
    }

    /* The adapter plugged in again, of which the firmware notifies the
     * battery alone, as some laptops' do. */
    Method (\RPLG, 0, NotSerialized)
    {
        \_SB.AC.ACST = One
        \_SB.BAT0.BSTS = 0x02
        \_SB.BAT0.BRAT = 5000
        Notify (\_SB.BAT0, 0x80)
    }

    /* The battery worn to a full charge of 24000 mWh, its information
     * changed. */
    Method (\RWRN, 0, NotSerialized)
    {
        \_SB.BAT0.BFCC = 24000
        Notify (\_SB.BAT0, 0x81)
    }

    /* The battery taken out of its slot. */
    Method (\ROUT, 0, NotSerialized)
    {
        \_SB.BAT0.BSTA = 0x0F
        Notify (\_SB.BAT0, 0x81)
    }

    /* The battery put back. */
    Method (\RINS, 0, NotSerialized)
    {
        \_SB.BAT0.BSTA = 0x1F
        Notify (\_SB.BAT0, 0x81)
    }

    /* The battery drained to 18000 mWh with no Notify, which only the
     * kernel's refresh of every minute finds. */
    Method (\RDRN, 0, NotSerialized)
    {
        \_SB.BAT0.BREM = 18000
    }
}
