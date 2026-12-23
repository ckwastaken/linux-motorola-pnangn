#!/bin/sh
# Motorola Moto G 5G (2023) (pnangn) mainline Linux initramfs /init
#
# Features:
#   - Brings up USB gadget: ACM serial debug shell (/dev/ttyGS0) + CDC-NCM
#     Ethernet (phone 172.16.42.1/24, host 172.16.42.2/24)
#   - Auto-detects Linux rootfs on microSD card (/dev/mmcblk0p* / mmcblk1p*),
#     honoring explicit root= on kernel cmdline (device, LABEL=, UUID=, PARTLABEL=)
#   - Exposes ALL bundled signed Qualcomm/Motorola firmware in /run/pnangn-firmware
#     (matching firmware_class.path=/run/pnangn-firmware) AND overlays it read-only
#     onto the SD card rootfs's /lib/firmware (or /usr/lib/firmware) so both the
#     kernel and userspace daemons (rmtfs, tqftpserv, bluez, etc.) see every blob
#     without modifying the SD card
#   - Falls back to an interactive root shell on both tty1 and /dev/ttyGS0

export PATH=/bin:/sbin:/usr/bin:/usr/sbin
/bin/busybox --install -s /bin

mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/pts /tmp /run /config /pstore /newroot
mount -t devpts devpts /dev/pts 2>/dev/null || true
mount -t tmpfs tmpfs /tmp
mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs /run
mount -t configfs none /config 2>/dev/null || true
mount -t pstore pstore /pstore 2>/dev/null || true

log() {
	echo "pnangn-init: $*" > /dev/kmsg 2>/dev/null || true
	echo "pnangn-init: $*" > /dev/tty0 2>/dev/null || true
	echo "pnangn-init: $*"
}

log "=== mainline $(uname -r) init on pnangn ==="

# ---------------------------------------------------------------------------
# 1. USB Gadget (ACM serial + CDC-NCM network) — bounded, non-fatal
# ---------------------------------------------------------------------------
setup_usb_gadget() {
	[ -d /config/usb_gadget ] || return 0
	local G=/config/usb_gadget/g1
	mkdir -p "$G" || return 0
	(
		cd "$G" || exit 1
		echo 0x1d6b > idVendor
		echo 0x0104 > idProduct
		mkdir -p strings/0x409
		echo pnangn-mainline > strings/0x409/serialnumber
		echo "Motorola" > strings/0x409/manufacturer
		echo "Moto G 5G 2023 Mainline" > strings/0x409/product
		mkdir -p functions/acm.gs0 functions/ncm.usb0 configs/c.1/strings/0x409
		echo 02:00:00:43:50:01 > functions/ncm.usb0/dev_addr
		echo 02:00:00:43:50:02 > functions/ncm.usb0/host_addr
		echo "acm+ncm" > configs/c.1/strings/0x409/configuration
		ln -sf functions/acm.gs0 configs/c.1/
		ln -sf functions/ncm.usb0 configs/c.1/

		local udc=""
		for i in 1 2 3 4 5; do
			udc=$(ls /sys/class/udc 2>/dev/null | head -n 1)
			[ -n "$udc" ] && break
			sleep 0.2
		done
		if [ -n "$udc" ]; then
			echo "$udc" > UDC 2>/dev/null && log "USB gadget bound to $udc"
			if [ -r functions/ncm.usb0/ifname ]; then
				local iface
				iface=$(cat functions/ncm.usb0/ifname)
				ip link set lo up 2>/dev/null || true
				ip link set "$iface" up 2>/dev/null || true
				ip addr add 172.16.42.1/24 dev "$iface" 2>/dev/null || true
				log "USB NCM ready: $iface (172.16.42.1/24)"
			fi
		else
			log "USB UDC not ready yet (continuing boot)"
		fi
	)
}
setup_usb_gadget

# ---------------------------------------------------------------------------
# 2. Stage bundled firmware into /run/pnangn-firmware (survives switch_root)
# ---------------------------------------------------------------------------
stage_firmware() {
	mkdir -p /run/pnangn-firmware /run/pnangn-modem-ro
	if [ -d /lib/firmware ]; then
		log "staging built-in firmware into /run/pnangn-firmware ..."
		cp -a /lib/firmware/. /run/pnangn-firmware/
		# Free initramfs copy after staging to reclaim RAM
		rm -rf /lib/firmware
	else
		log "WARNING: no /lib/firmware found in initramfs"
	fi

	# Mount the untouched internal Android modem_a/modem_b partition read-only
	# to symlink the large modem/adsp/cdsp/mannar blobs without bloating boot.img.
	local mdev="" u i f base
	for i in $(seq 1 30); do
		for u in /sys/class/block/*/uevent; do
			if grep -qx "PARTNAME=modem_a" "$u" || grep -qx "PARTNAME=modem_b" "$u"; then
				mdev="/dev/$(sed -n 's/^DEVNAME=//p' "$u")"
				[ -b "$mdev" ] && break 2
			fi
		done
		sleep 0.1
	done
	if [ -n "$mdev" ]; then
		if mount -t ext2 -o ro "$mdev" /run/pnangn-modem-ro 2>/dev/null || \
		   mount -o ro "$mdev" /run/pnangn-modem-ro 2>/dev/null; then
			log "mounted $mdev read-only at /run/pnangn-modem-ro"
			if [ -d /run/pnangn-modem-ro/image ]; then
				for f in /run/pnangn-modem-ro/image/modem.* \
				         /run/pnangn-modem-ro/image/adsp.* \
				         /run/pnangn-modem-ro/image/cdsp.*; do
					[ -e "$f" ] || continue
					base="${f##*/}"
					[ -e "/run/pnangn-firmware/$base" ] || \
						ln -s "$f" "/run/pnangn-firmware/$base"
				done
				if [ -e /run/pnangn-modem-ro/image/mannar/qdsp6m.qdb ] && \
				   [ ! -e /run/pnangn-firmware/mannar/qdsp6m.qdb ]; then
					mkdir -p /run/pnangn-firmware/mannar
					ln -s /run/pnangn-modem-ro/image/mannar/qdsp6m.qdb \
						/run/pnangn-firmware/mannar/qdsp6m.qdb
				fi
			fi
		else
			log "WARNING: failed to mount $mdev read-only"
		fi
	else
		log "WARNING: internal modem_a/modem_b partition not found"
	fi

	if [ -w /sys/module/firmware_class/parameters/path ]; then
		printf %s /run/pnangn-firmware > /sys/module/firmware_class/parameters/path
	fi
	log "firmware staged ($(ls /run/pnangn-firmware | wc -l) top-level entries)"

	# Start ADSP remoteproc now if its early probe missed firmware before staging
	for r in /sys/class/remoteproc/remoteproc*; do
		[ -r "$r/name" ] || continue
		if [ "$(cat "$r/name")" = "adsp" ] && [ "$(cat "$r/state")" = "offline" ]; then
			echo start > "$r/state" 2>/dev/null && log "started adsp remoteproc" || \
				log "adsp start deferred"
		fi
	done
}
stage_firmware

# Parse kernel command line parameters
CMDLINE=$(cat /proc/cmdline)
ROOT_ARG=""
INIT_ARG=""
FORCE_SHELL=0
for tok in $CMDLINE; do
	case "$tok" in
		root=*) ROOT_ARG="${tok#root=}" ;;
		init=*) INIT_ARG="${tok#init=}" ;;
		shell|break=init|pnangn.shell=1) FORCE_SHELL=1 ;;
	esac
done

drop_shell() {
	log "Dropping to recovery/debug root shell."
	log "Detected block devices:"
	ls -l /dev/mmcblk* 2>/dev/null | while read -r l; do log "  $l"; done
	if [ -e /dev/ttyGS0 ]; then
		(
			while true; do
				[ -e /dev/ttyGS0 ] || { sleep 1; continue; }
				setsid sh -c 'exec sh -i </dev/ttyGS0 >/dev/ttyGS0 2>&1'
				sleep 1
			done
		) &
	fi
	while true; do
		if [ -e /dev/tty1 ]; then
			setsid sh -c 'exec sh -i </dev/tty1 >/dev/tty1 2>&1'
		elif [ -e /dev/tty0 ]; then
			setsid sh -c 'exec sh -i </dev/tty0 >/dev/tty0 2>&1'
		else
			exec sh -i
		fi
		sleep 1
	done
}

[ "$FORCE_SHELL" = "1" ] && drop_shell

# ---------------------------------------------------------------------------
# 3. Resolve & mount SD card rootfs
# ---------------------------------------------------------------------------
resolve_root_spec() {
	local spec="$1"
	case "$spec" in
		/dev/*)
			[ -b "$spec" ] && echo "$spec"
			;;
		LABEL=*|UUID=*|PARTLABEL=*|PARTUUID=*)
			local key="${spec%%=*}"
			local val="${spec#*=}"
			local dev
			case "$key" in
				LABEL)
					blkid 2>/dev/null | grep -F "LABEL=\"$val\"" | cut -d: -f1 | head -n 1
					;;
				UUID)
					blkid 2>/dev/null | grep -F "UUID=\"$val\"" | cut -d: -f1 | head -n 1
					;;
				PARTLABEL)
					for u in /sys/class/block/*/uevent; do
						if grep -qx "PARTNAME=$val" "$u"; then
							dev="/dev/$(sed -n 's/^DEVNAME=//p' "$u")"
							[ -b "$dev" ] && echo "$dev" && break
						fi
					done
					;;
				PARTUUID)
					blkid 2>/dev/null | grep -F "PARTUUID=\"$val\"" | cut -d: -f1 | head -n 1
					;;
			esac
			;;
	esac
}

find_init_in_root() {
	local mnt="$1"
	if [ -n "$INIT_ARG" ] && [ -x "$mnt$INIT_ARG" ]; then
		echo "$INIT_ARG"
		return 0
	fi
	for cand in /sbin/init /usr/lib/systemd/systemd /lib/systemd/systemd /bin/sh; do
		if [ -x "$mnt$cand" ] || [ -L "$mnt$cand" ]; then
			echo "$cand"
			return 0
		fi
	done
	return 1
}

try_mount_candidate() {
	local dev="$1"
	local fstype
	[ -b "$dev" ] || return 1
	for fstype in ext4 f2fs btrfs ext3 ext2; do
		if mount -t "$fstype" -o rw,noatime "$dev" /newroot 2>/dev/null; then
			if find_init_in_root /newroot >/dev/null 2>&1; then
				log "mounted rootfs: $dev ($fstype)"
				return 0
			fi
			umount /newroot 2>/dev/null || true
		fi
	done
	return 1
}

log "waiting for microSD card (/dev/mmcblk*) ..."
FOUND_DEV=""
for i in $(seq 1 150); do
	# 1. Honor explicit root= if given
	if [ -n "$ROOT_ARG" ]; then
		CAND=$(resolve_root_spec "$ROOT_ARG")
		if [ -n "$CAND" ] && try_mount_candidate "$CAND"; then
			FOUND_DEV="$CAND"
			break
		fi
	else
		# 2. Prefer labeled root partitions (pmOS_root, rootfs, root, linux)
		for lbl in pmOS_root rootfs root linux nixos; do
			CAND=$(resolve_root_spec "LABEL=$lbl")
			if [ -n "$CAND" ] && try_mount_candidate "$CAND"; then
				FOUND_DEV="$CAND"
				break 2
			fi
		done
		# 3. Scan SD partitions: check p2 before p1 (handles boot+root layouts)
		for dev in /dev/mmcblk0p2 /dev/mmcblk0p3 /dev/mmcblk0p1 /dev/mmcblk0p4 \
		           /dev/mmcblk1p2 /dev/mmcblk1p3 /dev/mmcblk1p1 /dev/mmcblk1p4 \
		           /dev/mmcblk0p* /dev/mmcblk1p*; do
			[ -b "$dev" ] || continue
			if try_mount_candidate "$dev"; then
				FOUND_DEV="$dev"
				break 2
			fi
		done
	fi
	sleep 0.1
done

if [ -z "$FOUND_DEV" ]; then
	log "ERROR: no bootable Linux rootfs found on microSD card!"
	[ -n "$ROOT_ARG" ] && log "  (requested root=$ROOT_ARG)"
	drop_shell
fi

REAL_INIT=$(find_init_in_root /newroot)
log "selected init: $REAL_INIT"

# ---------------------------------------------------------------------------
# 4. Expose firmware inside the SD card rootfs (non-destructive overlay)
# ---------------------------------------------------------------------------
if [ -d /run/pnangn-firmware ]; then
	FW_TARGET="/newroot/lib/firmware"
	if [ -L /newroot/lib ]; then
		FW_TARGET="/newroot/usr/lib/firmware"
	fi
	if [ -d "$FW_TARGET" ]; then
		if mount -t overlay overlay \
			-o "ro,lowerdir=/run/pnangn-firmware:$FW_TARGET" \
			"$FW_TARGET" 2>/dev/null; then
			log "mounted read-only firmware overlay at $FW_TARGET"
		else
			log "overlay unavailable; falling back to bind-mount at $FW_TARGET"
			mount --bind /run/pnangn-firmware "$FW_TARGET" 2>/dev/null || true
		fi
	else
		mkdir -p "$FW_TARGET" 2>/dev/null || true
		mount --bind /run/pnangn-firmware "$FW_TARGET" 2>/dev/null || true
		log "bind-mounted firmware at $FW_TARGET"
	fi
fi

# ---------------------------------------------------------------------------
# 5. Switch root into SD card Linux OS
# ---------------------------------------------------------------------------
umount /config /pstore /tmp /dev/pts 2>/dev/null || true
mkdir -p /newroot/dev /newroot/sys /newroot/proc /newroot/run
mount -o move /dev /newroot/dev
mount -o move /sys /newroot/sys
mount -o move /proc /newroot/proc
mount -o move /run /newroot/run

log "switching root to $FOUND_DEV ($REAL_INIT)"
exec switch_root /newroot "$REAL_INIT"

log "ERROR: switch_root failed!"
drop_shell
