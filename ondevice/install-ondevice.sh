#!/bin/sh
# Install the on-device spectrum service onto the router's flash. Run this ON the router,
# from the unpacked ondevice/ directory. Idempotent; safe to re-run to update.
set -e
SRC=$(cd "$(dirname "$0")" && pwd)
DIR=/root/spectrum
mkdir -p "$DIR/web" "$DIR/px"
cp "$SRC/spectrumd" "$SRC/spectrum-up.sh" "$SRC/mt7915e_shot.ko" "$DIR/"
cp "$SRC/px/m2.bin" "$DIR/px/"
cp "$SRC"/web/* "$DIR/web/"
chmod +x "$DIR/spectrumd" "$DIR/spectrum-up.sh"
cp "$SRC/spectrumd.init" /etc/init.d/spectrumd
chmod +x /etc/init.d/spectrumd
/etc/init.d/spectrumd enable
echo "installed to $DIR and enabled at boot."
echo "start now:  /etc/init.d/spectrumd start"
echo "then open:  http://<router-ip>:$(grep -o 'PORT=[0-9]*' /etc/init.d/spectrumd | cut -d= -f2)/"
