# Thunar's removable media, archive and audio tag integration.
{ pkgs, ... }:
{
  programs.thunar.plugins = with pkgs; [
    thunar-volman
    thunar-archive-plugin
    thunar-media-tags-plugin
  ];

  # Xfconf reads these defaults until the account sets its own preferences.
  environment.etc."xdg/rach2-xfce/xfce4/xfconf/xfce-perchannel-xml/thunar-volman.xml".text = ''
    <?xml version="1.0" encoding="UTF-8"?>
    <channel name="thunar-volman" version="1.0">
      <property name="automount-drives" type="empty">
        <property name="enabled" type="bool" value="true"/>
      </property>
      <property name="automount-media" type="empty">
        <property name="enabled" type="bool" value="true"/>
      </property>
      <property name="autobrowse" type="empty">
        <property name="enabled" type="bool" value="true"/>
      </property>
      <property name="autorun" type="empty">
        <property name="enabled" type="bool" value="false"/>
      </property>
      <property name="autoopen" type="empty">
        <property name="enabled" type="bool" value="false"/>
      </property>
    </channel>
  '';

  # The FAT drivers accept uid, gid and umask. They already use UTF-8 and
  # check a dirty volume at mount; Linux's other FAT options fail with EINVAL.
  # An error on a volume of ext2, ext3 or ext4 makes that volume read-only,
  # whatever its superblock asks for.
  environment.etc."udisks2/mount_options.conf".text = ''
    [defaults]
    vfat_defaults=uid=$UID,gid=$GID,umask=0077
    vfat_allow=uid=$UID,gid=$GID,umask
    exfat_defaults=uid=$UID,gid=$GID,umask=0077
    exfat_allow=uid=$UID,gid=$GID,umask
    ext2_defaults=errors=remount-ro
    ext2_allow=errors=remount-ro
    ext3_defaults=errors=remount-ro
    ext3_allow=errors=remount-ro
    ext4_defaults=errors=remount-ro
    ext4_allow=errors=remount-ro
  '';

  # Rach2's block devices have no USB ancestor. Match the whole disk's
  # removable attribute on it and its partitions. Its name identifies the
  # attached drive for UDisks when there is no hardware path or serial.
  # Keep the internal volumes and the development stick's Rach2 partitions
  # out of the desktop.
  services.udev.packages = [
    (pkgs.writeTextDir "lib/udev/rules.d/99-rach2-removable.rules" ''
      ACTION=="remove", GOTO="rach2_removable_end"
      SUBSYSTEM!="block", GOTO="rach2_removable_end"
      KERNEL!="disk[0-9]*", GOTO="rach2_removable_end"
      ENV{DEVTYPE}=="partition", IMPORT{parent}="ID_PART_TABLE_UUID"
      ATTRS{removable}=="1", GOTO="rach2_usb_disk"
      GOTO="rach2_system_disk"
      LABEL="rach2_usb_disk"
      ENV{DEVTYPE}=="disk", ENV{ID_PATH}=="", ENV{ID_PATH}="rach2-$kernel"
      ENV{DEVTYPE}=="disk", ENV{ID_MODEL}="$attr{device/model}", ENV{ID_VENDOR}="$attr{device/vendor}"
      ENV{ID_PART_TABLE_UUID}=="1acef00d|0x1acef00d|1acef00d-0f1e-4d2c-8b3a-c0ffee000001", GOTO="rach2_system_disk"
      ENV{ID_PART_ENTRY_UUID}=="1acef00d-*", GOTO="rach2_system_disk"
      ENV{ID_PART_ENTRY_NAME}=="Rach2*", GOTO="rach2_system_disk"
      ENV{ID_FS_LABEL}=="RACH2BOOT|RACH2RECOV|Rach2_data", GOTO="rach2_system_disk"
      ENV{ID_BUS}="usb", ENV{UDISKS_SYSTEM}="0", ENV{UDISKS_AUTO}="1", GOTO="rach2_removable_end"
      LABEL="rach2_system_disk"
      ENV{UDISKS_SYSTEM}="1", ENV{UDISKS_AUTO}="0", ENV{UDISKS_IGNORE}="1"
      LABEL="rach2_removable_end"
    '')
  ];
}
