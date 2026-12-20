# readers.sh: start, as the account `test`, four memload loads of 16 workers
# that each write a file of 32 MiB under /data and then read random pages of
# it for 3000 s: 64 readers of 2 GiB of files, whose reads compete with
# swap's writes for the disk while case 3's runaway fills memory. Run as root
# on the guest after prep.sh, with memload built static at /data/ml:
# ssh ... 'sh -s' < readers.sh
set -u
for i in 1 2 3 4; do
    rm -rf /data/sl$i
    mkdir -p /data/sl$i
    chown test:test /data/sl$i
    (cd /data/sl$i && setsid busybox chpst -u test:test /data/ml load /data/sl$i 512 100 100 16 0 3000 0 \
        > /data/sl$i.out 2>&1 < /dev/null &)
done
sleep 45
tail -n 1 /data/sl1.out
