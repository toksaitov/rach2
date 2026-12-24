# shellcheck shell=sh
# extprofile.sh: the features of the volumes this tree makes images of.
#
# Sourced by the scripts that run mke2fs. `ext_profile TYPE` prints the words
# to give mke2fs for a volume of TYPE, ext2, ext3 or ext4, and `ext_words
# TYPE` the feature words its superblock must then have, compatible,
# incompatible and read-only, in decimal. Each returns 1 for another type.
#
# `none` first takes away whatever a host's mke2fs.conf would add, so the
# features are the names here and no others, whatever e2fsprogs the host has:
#
# * ext2 has what Rach2's driver wrote before it had a journal. extra_isize
#   keeps room in each inode for nanoseconds and times past 2038.
# * ext3 is ext2 with a journal and indexed directories, and no more: with
#   extra_isize, blkid(8) would call it ext4.
# * ext4 is what the mke2fs of this system gives it (vendor/e2fsprogs'
#   mke2fs.conf).
#
# Each keeps resize_inode, whose room for descriptors a grow needs. ext_attr is
# left out: a driver sets it with a volume's first attribute.
ext_profile() {
    case $1 in
        ext2) set -- ext2 sparse_super,large_file,filetype,resize_inode,extra_isize ;;
        ext3) set -- ext3 sparse_super,large_file,filetype,resize_inode,has_journal,dir_index ;;
        ext4)
            set -- ext4 sparse_super,large_file,filetype,resize_inode,has_journal,dir_index
            set -- ext4 "$2,extent,64bit,flex_bg,huge_file,dir_nlink,extra_isize"
            set -- ext4 "$2,metadata_csum,metadata_csum_seed,orphan_file"
            ;;
        *)
            echo "extprofile: $1 is not ext2, ext3 or ext4" >&2
            return 1
            ;;
    esac
    echo "-t $1 -b 4096 -I 256 -O none,$2"
}

ext_words() {
    case $1 in
        ext2) echo "16 2 67" ;;
        ext3) echo "52 2 3" ;;
        ext4) echo "4148 8898 1131" ;;
        *) return 1 ;;
    esac
}
