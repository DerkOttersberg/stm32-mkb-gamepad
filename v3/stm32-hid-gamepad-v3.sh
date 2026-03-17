#!/bin/sh
# USB HID gadget setup for v3: gamepad (hidg0) + keyboard (hidg1) + mouse (hidg2)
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

# Check if all 3 HID devices already exist
if [ -e /dev/hidg0 ] && [ -e /dev/hidg1 ] && [ -e /dev/hidg2 ]; then
    echo "All HID devices already present"
    exit 0
fi

# Tear down existing gadget
if [ -f "$G/UDC" ]; then
    echo '' > "$G/UDC" 2>/dev/null || true
fi
rm -f "$G/configs/c.1/hid.usb0" 2>/dev/null || true
rm -f "$G/configs/c.1/hid.usb1" 2>/dev/null || true
rm -f "$G/configs/c.1/hid.usb2" 2>/dev/null || true
rmdir "$G/functions/hid.usb0" 2>/dev/null || true
rmdir "$G/functions/hid.usb1" 2>/dev/null || true
rmdir "$G/functions/hid.usb2" 2>/dev/null || true
rmdir "$G/configs/c.1/strings/0x409" 2>/dev/null || true
rmdir "$G/configs/c.1" 2>/dev/null || true
rmdir "$G/strings/0x409" 2>/dev/null || true
rmdir "$G" 2>/dev/null || true

mkdir -p "$G"
mkdir -p "$G/strings/0x409"
mkdir -p "$G/configs/c.1/strings/0x409"

echo 0x1d6b > "$G/idVendor"
echo 0x0104 > "$G/idProduct"
echo 0x0100 > "$G/bcdDevice"
echo 0x0200 > "$G/bcdUSB"

echo 'STM32' > "$G/strings/0x409/manufacturer"
echo 'STM32 HID Bridge v3' > "$G/strings/0x409/product"
if [ -r /etc/machine-id ]; then
    cut -c1-12 /etc/machine-id > "$G/strings/0x409/serialnumber"
else
    echo '123456789abc' > "$G/strings/0x409/serialnumber"
fi

echo 'Gamepad + Keyboard + Mouse bridge' > "$G/configs/c.1/strings/0x409/configuration"
echo 250 > "$G/configs/c.1/MaxPower"

# ─── Function 0: Gamepad (hidg0) ───
mkdir -p "$G/functions/hid.usb0"
echo 0 > "$G/functions/hid.usb0/protocol"
echo 0 > "$G/functions/hid.usb0/subclass"
echo 8 > "$G/functions/hid.usb0/report_length"
printf '\x05\x01\x09\x05\xA1\x01\x05\x09\x19\x01\x29\x10\x15\x00\x25\x01\x95\x10\x75\x01\x81\x02\x05\x01\x09\x39\x15\x00\x25\x07\x35\x00\x46\x3B\x01\x65\x14\x75\x04\x95\x01\x81\x42\x65\x00\x75\x04\x95\x01\x81\x03\x09\x30\x09\x31\x09\x32\x09\x35\x15\x00\x26\xFF\x00\x75\x08\x95\x04\x81\x02\x06\x00\xFF\x09\x20\x15\x00\x26\xFF\x00\x75\x08\x95\x01\x81\x02\xC0' > "$G/functions/hid.usb0/report_desc"

# ─── Function 1: Keyboard (hidg1) ───
mkdir -p "$G/functions/hid.usb1"
echo 1 > "$G/functions/hid.usb1/protocol"
echo 1 > "$G/functions/hid.usb1/subclass"
echo 8 > "$G/functions/hid.usb1/report_length"
# Standard boot keyboard: modifier byte + reserved + 6 keycodes
printf '\x05\x01\x09\x06\xA1\x01\x05\x07\x19\xE0\x29\xE7\x15\x00\x25\x01\x75\x01\x95\x08\x81\x02\x95\x01\x75\x08\x81\x01\x95\x06\x75\x08\x15\x00\x26\xFF\x00\x05\x07\x19\x00\x2A\xFF\x00\x81\x00\xC0' > "$G/functions/hid.usb1/report_desc"

# ─── Function 2: Mouse (hidg2) ───
mkdir -p "$G/functions/hid.usb2"
echo 2 > "$G/functions/hid.usb2/protocol"
echo 1 > "$G/functions/hid.usb2/subclass"
echo 4 > "$G/functions/hid.usb2/report_length"
# Standard boot mouse: 3 buttons + X + Y + wheel
printf '\x05\x01\x09\x02\xA1\x01\x09\x01\xA1\x00\x05\x09\x19\x01\x29\x03\x15\x00\x25\x01\x95\x03\x75\x01\x81\x02\x95\x01\x75\x05\x81\x01\x05\x01\x09\x30\x09\x31\x09\x38\x15\x81\x25\x7F\x75\x08\x95\x03\x81\x06\xC0\xC0' > "$G/functions/hid.usb2/report_desc"

# Link all functions into configuration
ln -s "$G/functions/hid.usb0" "$G/configs/c.1/hid.usb0"
ln -s "$G/functions/hid.usb1" "$G/configs/c.1/hid.usb1"
ln -s "$G/functions/hid.usb2" "$G/configs/c.1/hid.usb2"

# Bind to UDC
echo "$UDC" > "$G/UDC"

echo "USB gadget v3 ready: hidg0(gamepad) hidg1(keyboard) hidg2(mouse)"
