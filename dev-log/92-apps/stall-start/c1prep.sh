# c1prep.sh: for ../stall-runaway/soak.sh's PREP, case 1's stand-ins for the
# LENOVO's programs as task 6669 ran them: a cold tmpfs of 3300 MiB at
# /run/cold holding 1536 MiB from /dev/urandom and 1152 MiB more of it in
# base64, and gcstorm (../unity-segv/gcstorm.c, the static program GCSTORM
# names) as `test` with 24 workers, 4 GiB anonymous and a 2 GiB file for
# 2400 s. Its output goes to $R/prep.log, and gcstorm's result after the run
# to $R/gcstorm.txt.

prep()
{
    g 'mkdir -p /run/cold && mount -t tmpfs -o size=3300m cold /run/cold &&
       dd if=/dev/urandom of=/run/cold/raw bs=1M count=1536 2> /dev/null &&
       dd if=/dev/urandom bs=1M count=864 2> /dev/null | base64 > /run/cold/text
       du -sh /run/cold' > "$R/prep.log" 2>&1
    g 'mkdir -p /data/t && chown test /data/t && cat > /data/t/gcstorm &&
       chmod 755 /data/t/gcstorm' < "$GCSTORM" >> "$R/prep.log" 2>&1
    g "setsid sh -c 'cd /data/t; setpriv --reuid=test --regid=users --clear-groups /data/t/gcstorm /data/t 2400 24 4096 2048 > out 2> err; echo \$? > status' > /dev/null 2>&1 < /dev/null &"
    sleep 15
    g 'tail -n 2 /data/t/out; free -m' >> "$R/prep.log" 2>&1
}

post()
{
    g 'cd /data/t; echo "gcstorm: status $(cat status 2> /dev/null || echo running)"
       tail -n 1 out; head -n 20 err' > "$R/gcstorm.txt" 2>&1
}
