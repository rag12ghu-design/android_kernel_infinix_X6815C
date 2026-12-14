### AnyKernel3 Ramdisk Mod Script
## osm0sis @ xda-developers
## Customized for Infinix Zero 5G 2023 (X6815C / MT6877 Dimensity 920)

### AnyKernel setup
# global properties
properties() { '
kernel.string=Underground Kernel Build #53 Universal (4.19.191+) for Infinix Zero 5G 2023 (X6815C)
do.devicecheck=1
do.modules=0
do.systemless=1
do.cleanup=1
do.cleanuponabort=0
device.name1=X6815C
device.name2=Infinix-X6815C
device.name3=x6815c
device.name4=pearl
device.name5=mt6877
supported.versions=11, 12, 12.0, 13, 13.0, 14, 14.0, 15, 15.0, 16, 16.0
supported.patchlevels=
supported.vendorpatchlevels=
'; } # end properties

### AnyKernel install
# boot shell variables
BLOCK=boot;
IS_SLOT_DEVICE=auto;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;

# import functions/variables and setup patching - see for reference (DO NOT REMOVE)
. tools/ak3-core.sh;

# Display installation banner
ui_print " ";
ui_print "  --> Flashing Underground Kernel Build #53 Universal (4.19.191+)...";
ui_print "  --> Preserving native local ROM ramdisk, fstab, DTB and DTBO...";
ui_print "  --> Injecting Linux 4.19.191+ Image.gz (8MHz SPI touch, stock LFR & CPU voltages)...";
ui_print "  --> Keeping native vendor firmware & vendor modules intact...";

# Unpack local boot partition
dump_boot;

# Repack boot image with new Image.gz ONLY while preserving local ramdisk, fstab, dtb and dtbo
write_boot;

ui_print " ";
ui_print "  [SUCCESS] Underground Kernel Build #53 Universal installed!";
ui_print "  [NOTE] Compatible with Stock XOS 12/13, LineageOS, HyperOS and AOSP.";
ui_print " ";
## end boot install
