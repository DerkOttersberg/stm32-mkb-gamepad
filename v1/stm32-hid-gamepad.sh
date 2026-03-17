#!/bin/sh
set -eu

G=/sys/kernel/config/usb_gadget/gamepad
UDC=49000000.usb-otg

modprobe libcomposite
modprobe usb_f_hid

if ! mountpoint -q /sys/kernel/config; then
    mount -t configfs none /sys/kernel/config
fi

if [ ! -d "/sys/class/udc/$UDC" ]; then
    echo "UDC $UDC not present" >&2
    exit 1
fi

mkdir -p "$G"

CURRENT_GADGET=""
if [ -r "/sys/class/udc/$UDC/function" ]; then
    CURRENT_GADGET=$(cat "/sys/class/udc/$UDC/function" 2>/dev/null || true)
fi

if [ "$CURRENT_GADGET" = "gamepad" ] && [ -e /dev/hidg0 ]; then
    exit 0
fi

if [ -n "$CURRENT_GADGET" ] && [ -f "/sys/kernel/config/usb_gadget/$CURRENT_GADGET/UDC" ]; then
    echo '' > "/sys/kernel/config/usb_gadget/$CURRENT_GADGET/UDC" || true
fi
if [ -f "$G/UDC" ]; then
    echo '' > "$G/UDC" || true
fi

rm -f "$G/configs/c.1/hid.usb0" || true
rmdir "$G/functions/hid.usb0" 2>/dev/null || true

mkdir -p "$G/strings/0x409"
mkdir -p "$G/configs/c.1/strings/0x409"
mkdir -p "$G/functions/hid.usb0"

echo 0x1d6b > "$G/idVendor"
echo 0x0104 > "$G/idProduct"
echo 0x0100 > "$G/bcdDevice"
echo 0x0200 > "$G/bcdUSB"

echo 'STM32' > "$G/strings/0x409/manufacturer"
echo 'STM32 HID Gamepad Bridge' > "$G/strings/0x409/product"
if [ -r /etc/machine-id ]; then
    cut -c1-12 /etc/machine-id > "$G/strings/0x409/serialnumber"
else
    echo '123456789abc' > "$G/strings/0x409/serialnumber"
fi

echo 'Keyboard and mouse gamepad bridge' > "$G/configs/c.1/strings/0x409/configuration"
echo 250 > "$G/configs/c.1/MaxPower"

echo 0 > "$G/functions/hid.usb0/protocol"
echo 0 > "$G/functions/hid.usb0/subclass"
echo 8 > "$G/functions/hid.usb0/report_length"
printf '\x05\x01\x09\x05\xA1\x01\x05\x09\x19\x01\x29\x10\x15\x00\x25\x01\x95\x10\x75\x01\x81\x02\x05\x01\x09\x39\x15\x00\x25\x07\x35\x00\x46\x3B\x01\x65\x14\x75\x04\x95\x01\x81\x42\x65\x00\x75\x04\x95\x01\x81\x03\x09\x30\x09\x31\x09\x32\x09\x35\x15\x00\x26\xFF\x00\x75\x08\x95\x04\x81\x02\x06\x00\xFF\x09\x20\x15\x00\x26\xFF\x00\x75\x08\x95\x01\x81\x02\xC0' > "$G/functions/hid.usb0/report_desc"

ln -s "$G/functions/hid.usb0" "$G/configs/c.1/hid.usb0"

echo "$UDC" > "$G/UDC"