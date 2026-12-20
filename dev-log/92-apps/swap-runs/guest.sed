# guest.sed: turn tools/lenovo/memaccept/guest.sh into a guest with the
# Lenovo's disk controller, AHCI, a 4 GiB /data and a QMP socket at DIR/qmp.
# Run the copy from the repository's root.
s|^D=\$(cd "\$(dirname "\$0")" && pwd)$|D=$(pwd)/tools/lenovo/memaccept|
s|-drive "file=\$dir/disk.img,format=raw,if=ide,index=0,media=disk"|-drive "if=none,id=d0,file=$dir/disk.img,format=raw" -device ahci,id=ahci0 -device ide-hd,drive=d0,bus=ahci0.0 -qmp "unix:$dir/qmp,server=on,wait=off"|
s|seek=\$((1026 + swap))|seek=$((4098 + swap))|
s|2048:2097152:83 2099200:|2048:8388608:83 8390656:|
s|-E offset=1048576 "\$disk" 262144|-E offset=1048576 "$disk" 1048576|
s|mkswap -q -o \$((2099200 \* 512))|mkswap -q -o $((8390656 * 512))|
