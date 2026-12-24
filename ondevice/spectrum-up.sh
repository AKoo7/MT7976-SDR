#!/bin/sh
# Bring the JIDU AX6000 radio into ICAP spectrum mode for spectrumd. Idempotent.
# Runs on the router (called by the init script). Mirrors the kit's host setup.sh.
DIR=$(dirname "$0")
K='/sys/kernel/debug/ieee80211/*/mt76/icap_shot'
if ! ls $K >/dev/null 2>&1; then
	rmmod mt7915e 2>/dev/null
	insmod "$DIR/mt7915e_shot.ko" 2>/dev/null || insmod mt7915e
	i=0; until ls $K >/dev/null 2>&1 || [ $i -ge 15 ]; do sleep 1; i=$((i+1)); done
fi
F=$(ls $K 2>/dev/null | head -1); [ -n "$F" ] || { echo "capture driver not loaded"; exit 1; }
D=${F%/icap_shot}; PH=$(basename ${D%/mt76})
[ -d /sys/class/net/tm0 ] || iw phy $PH interface add tm0 type monitor
P5=$(ls $K | sed -n 2p); P5=$(basename ${P5%/mt76/icap_shot})
[ -d /sys/class/net/tm1 ] || iw phy $P5 interface add tm1 type monitor
ip link set tm0 up; ip link set tm1 up
state(){ echo $((0x0231fd2c)) > $D/regidx; cat $D/regval; }
if [ "$(state)" != 0x00000004 ]; then
	iw dev tm0 set channel 1; mt76-test $PH set state=idle; cat "$DIR/px/m2.bin" > $D/icap_raw; sleep 1
fi
mt76-test $P5 set state=idle
echo Y > /sys/module/mt7915e/parameters/icap_retune
[ "$(state)" = 0x00000004 ] && echo "spectrum mode ready ($PH / $P5)" || { echo "spectrum mode did not start"; exit 1; }
