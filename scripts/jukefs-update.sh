#!/bin/sh
#
# jukefs-update.sh - build a new image, switch over, clean up the old one.
# runs at night from cron. whoever is listening right then won't notice.
#
#   jukefs-update.sh [-f] [update]   rebuild if anything changed
#   jukefs-update.sh mount           after a reboot (rc.local)
#   jukefs-update.sh gc              get rid of old images
#
# MUSIC, BASE, MKFS, LOCK from the environment or /etc/default/jukefs
#
# below $BASE:
#   images/juke-<time>.img
#   mnt/juke-<time>/  +  mnt/juke-<time>.loop (which loop device)
#   current -> mnt/juke-<time>       <- that's what jukehttpd reads
#
# cron, every night at 3:30:
#   30 3 * * *  root  /usr/local/sbin/jukefs-update.sh >>/var/log/jukefs.log 2>&1
#

set -e

[ -r /etc/default/jukefs ] && . /etc/default/jukefs
MUSIC=${MUSIC:-/srv/music}
BASE=${BASE:-/srv/juke}
MKFS=${MKFS:-mkfs.jukefs}
LOCK=${LOCK:-/var/lock/jukefs-update}

log() { echo "jukefs-update: $*"; }
die() { echo "jukefs-update: $*" >&2; exit 1; }

is_mounted() { grep -q " $1 jukefs " /proc/mounts; }

# is loop $1 attached to image $2?
bound_to() { losetup "$1" 2>/dev/null | grep -qF "$(basename "$2")"; }

current() { readlink "$BASE/current" 2>/dev/null || true; }

lock() {
	if ! mkdir "$LOCK" 2>/dev/null; then
		pid=$(cat "$LOCK/pid" 2>/dev/null || true)
		if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
			die "another update is running (pid $pid)"
		fi
		log "removing stale lock"
		rm -rf "$LOCK"
		mkdir "$LOCK" || die "cannot lock $LOCK"
	fi
	echo $$ > "$LOCK/pid"
	trap 'rm -f "$BASE"/images/*.tmp "$BASE"/images/*.start; rm -rf "$LOCK"' EXIT
	trap 'exit 1' INT TERM
}

# 2.6.20 doesn't clean up loop devices by itself, so we do it by hand
free_loop() {
	for dev in /dev/loop[0-9] /dev/loop[0-9][0-9]; do
		[ -b "$dev" ] || continue
		losetup "$dev" >/dev/null 2>&1 || { echo "$dev"; return 0; }
	done
	return 1
}

# mount_image <name>
mount_image() {
	img=$BASE/images/$1.img
	mnt=$BASE/mnt/$1
	mkdir -p "$mnt"
	tries=0
	until dev=$(free_loop) && losetup "$dev" "$img" 2>/dev/null; do
		tries=$((tries + 1))
		[ $tries -lt 5 ] || die "no free loop device"
		sleep 1
	done
	echo "$dev" > "$mnt.loop"
	if ! mount -t jukefs -o ro "$dev" "$mnt"; then
		losetup -d "$dev" || true
		rm -f "$mnt.loop"
		rmdir "$mnt"
		die "cannot mount $img"
	fi
}

# unmount everything except current. umount -l detaches right away and
# whoever is still streaming just keeps reading. the loop device only goes
# away once nobody uses it anymore -> the next run tries again
gc() {
	cur=$(current)
	for loopf in "$BASE"/mnt/juke-*.loop; do
		[ -e "$loopf" ] || continue
		name=$(basename "$loopf" .loop)
		[ "mnt/$name" != "$cur" ] || continue
		mnt=$BASE/mnt/$name
		if is_mounted "$mnt"; then
			umount -l "$mnt"
			log "detached $name"
		fi
		dev=$(cat "$loopf")
		if bound_to "$dev" "$name.img" && ! losetup -d "$dev" 2>/dev/null
		then
			log "$name is still in use, keeping it for now"
			continue
		fi
		rm -f "$loopf" "$BASE/images/$name.img"
		rmdir "$mnt" 2>/dev/null || true
		log "removed $name"
	done
	# leftovers from crashes and reboots
	for img in "$BASE"/images/juke-*.img; do
		[ -e "$img" ] || continue
		name=$(basename "$img" .img)
		if [ "mnt/$name" != "$cur" ] && [ ! -e "$BASE/mnt/$name.loop" ]; then
			rm -f "$img"
			rmdir "$BASE/mnt/$name" 2>/dev/null || true
			log "removed unused $name"
		fi
	done
}

update() {
	[ -d "$MUSIC" ] || die "$MUSIC: no such directory"
	mkdir -p "$BASE/images" "$BASE/mnt"
	cur=$(current)
	old=$BASE/images/${cur#mnt/}.img

	# find -newer notices deletions too, they change the dir mtime
	if [ -z "$FORCE" ] && [ -n "$cur" ] && [ -f "$old" ] &&
	   [ -z "$(find "$MUSIC" -newer "$old" | head -n 1)" ]; then
		log "no changes since ${cur#mnt/}"
		gc
		return 0
	fi

	name=juke-$(date +%Y%m%d-%H%M%S)
	while [ -e "$BASE/images/$name.img" ]; do
		sleep 1
		name=juke-$(date +%Y%m%d-%H%M%S)
	done
	img=$BASE/images/$name.img

	# the image gets the time the scan started. whatever shows up in
	# the meantime is just in next time
	: > "$img.start"
	"$MKFS" -q "$MUSIC" "$img.tmp" || die "mkfs.jukefs failed"
	touch -r "$img.start" "$img.tmp"
	rm -f "$img.start"
	mv "$img.tmp" "$img"

	mount_image "$name"
	if [ ! -d "$BASE/mnt/$name/all" ]; then
		umount "$BASE/mnt/$name"
		gc
		die "new image $name looks broken, keeping ${cur#mnt/}"
	fi

	# rename(2) is atomic. ln -sfn alone unlinks first and then there's
	# no music at all for a moment
	ln -sfn "mnt/$name" "$BASE/current.new"
	mv -T "$BASE/current.new" "$BASE/current"
	log "now serving $name"
	gc
}

remount() {
	cur=$(current)
	[ -n "$cur" ] || die "$BASE/current does not exist, run an update first"
	name=${cur#mnt/}
	if is_mounted "$BASE/$cur"; then
		log "$name is already mounted"
	else
		rm -f "$BASE/$cur.loop"
		mount_image "$name"
		log "mounted $name"
	fi
	gc
}

FORCE=
while getopts f opt; do
	case $opt in
	f) FORCE=1 ;;
	*) die "usage: jukefs-update.sh [-f] [update|mount|gc]" ;;
	esac
done
shift $((OPTIND - 1))

[ "$(id -u)" = 0 ] || die "must be run as root"
grep -q jukefs /proc/filesystems || modprobe jukefs 2>/dev/null ||
	die "the jukefs module is not loaded"
lock

case ${1:-update} in
update)	update ;;
mount)	remount ;;
gc)	gc ;;
*)	die "usage: jukefs-update.sh [-f] [update|mount|gc]" ;;
esac
