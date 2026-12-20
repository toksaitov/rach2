# rule.awk: from the sampler's lines, print for each second from FROM to TO
# the full pressure, the pages read back (activations) and sent out (pswpout
# plus zswpout) over the last 10 samples, their ratio, and whether the ratio
# reaches 16, stall_progress's part.
{
    t[NR] = $1
    for (i = 2; i < NF; i++) {
        if ($i == "workingset_activate_anon") a = $(i + 1)
        if ($i == "workingset_activate_file") f = $(i + 1)
        if ($i == "pswpout") p = $(i + 1)
        if ($i == "zswpout") z = $(i + 1)
        if ($i == "full") { u = $(i + 1); sub(/avg10=/, "", u) }
    }
    rd[NR] = a + f; out[NR] = p + z; full[NR] = u
    if (NR > 10 && $1 >= FROM && $1 <= TO) {
        dr = rd[NR] - rd[NR - 10]; dout = out[NR] - out[NR - 10]
        printf "%7.2f full %5.2f read10 %6d out10 %7d ratio %6s %s\n", $1, full[NR], dr, dout,
            dr ? sprintf("%.1f", dout / dr) : "-", (dout > 0 && dout >= 16 * dr) ? "progress" : ""
    }
}
