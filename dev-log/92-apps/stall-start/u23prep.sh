# u23prep.sh: for ../stall-runaway/soak.sh's PREP, the user test's U23 in each
# boot before its cases: wireguard-go in the guest (../ping-silence/wg.sh) and
# ../ping-silence/u23.sh, whose output goes to $R/u23.out and whose records,
# the boot's NAME.* in build/tmp/6676, to $R/u23. The status is u23.sh's, 0
# when the runaway alone died.

prep()
{
    sh dev-log/92-apps/ping-silence/wg.sh keys > "$R/u23.out" 2>&1 &&
        sh dev-log/92-apps/ping-silence/wg.sh guest >> "$R/u23.out" 2>&1 &&
        sh dev-log/92-apps/ping-silence/u23.sh "$name" >> "$R/u23.out" 2>&1
    rc=$?
    mkdir -p "$R/u23"
    cp build/tmp/6676/"$name".* "$R/u23/" 2> /dev/null
    return $rc
}

post()
{
    :
}
