#!/bin/bash
# churn.sh [shared] [generated] [own]: textures of a mod made, retired and destroyed over and over, in the run
# folder setup.sh makes (default: all). case/tests/churn_textures.ini has the game's draw made with eight
# textures at a time, of two sets that take turns every three seconds; with [Rendering]
# dx12_unload_idle_seconds = 1 the set not drawn with is let go of and read again for its next turn, and
# with share_duplicate_resources = 0 nothing else keeps what was let go of. (With a second for both the
# look and the time unused, what is drawn with is let go of at every look as well, and read again by
# the next draw: the more is made and destroyed.) What the game's device had of a texture let go of is
# destroyed by the release worker once its submission fences have signalled and its cache expires (the
# line "Destroyed once the lock was let go of" of vk_perf.txt).
# Each run is CHURN_SECONDS long (default 40) and at least 3000 frames. It has to end with the picture a
# short run ends with, which is not that of a run without the DLL; vk_perf.txt has to count unused
# resources of files let go of, objects of the game's device destroyed and references to objects of the
# D3D12 device let go of once the lock was, and vk_events.txt is to have no line with ***. Exits with 1
# when a run does not come to that.
#   shared     vk_share_textures = 1: the game reads textures in the memory the D3D12 device has them
#              in, and the memory destroyed has to be counted as such
#   generated  the same with 2 generated presents by an overlay thread and the frame drawn by 3
#              submissions, as frame generation presents: from another thread than the game's draws
#   own        with vk_share_textures = 0: the game's device has an image of its own of each
here="$(cd "$(dirname "$0")" && pwd)"
cd "$here/run" 2>/dev/null || { echo "no run folder: run setup.sh first"; exit 1; }
grep -q "^;dx12_unload_idle_seconds *=" d3dx.ini || { echo "d3dx.ini has no dx12_unload_idle_seconds: run setup.sh again"; exit 1; }

ok=1
restore() {
	[ ! -f d3dx.ini.churn ] || mv -f d3dx.ini.churn d3dx.ini
	rm -f Mods/churn_[ab][0-7].dds
	cp ../case/tests/test_texture.ini Mods/test.ini
}
trap restore EXIT
trap 'exit 1' INT TERM HUP

python ../make_churn.py Mods || exit 1
cp ../case/tests/churn_textures.ini Mods/test.ini || exit 1
picture() { grep "^middle\|^corner" | tr -d '\r' | tr '\n' ' '; }
background=$(./harness.exe --frames 60 --min-seconds 0.5 --pool --nodll 2>&1 | picture)
want=$(./harness.exe --frames 60 --min-seconds 0.5 --pool 2>&1 | picture)
if [ -z "$want" ] || [ "$want" = "$background" ]; then
	echo "FAIL  churn: a short run shows \"$want\", and \"$background\" without the DLL"
	exit 1
fi

# sum <what follows the number in the line of vk_perf.txt>: over the lines of the run
sum() {
	grep "Destroyed once the lock was let go of" vk_perf.txt 2>/dev/null | sed -n "s/.*[^0-9]\([0-9][0-9]*\) $1.*/\1/p" | awk '{n += $1} END {print n + 0}'
}

# run <label> <arguments of the harness> [key=value of [Rendering]...]
run() {
	local what=$1 arguments=$2 setting out status got bad= unloaded objects references memory shared
	shift 2
	cp d3dx.ini d3dx.ini.churn
	for setting in dx12_unload_idle_seconds=1 share_duplicate_resources=0 "$@"; do
		sed -i "s/^;\{0,1\}${setting%%=*} *=.*/${setting%%=*} = ${setting#*=}/" d3dx.ini
	done
	rm -f vk_events.txt vk_perf.txt
	out=$(./harness.exe --frames 3000 --min-seconds "${CHURN_SECONDS:-40}" --pool $arguments 2>&1); status=$?
	mv -f d3dx.ini.churn d3dx.ini
	got=$(echo "$out" | picture)
	[ $status = 0 ] || bad="$bad, exit $status"
	[ "$got" = "$want" ] || bad="$bad, the picture is \"$got\" and not \"$want\""
	! grep -q "\*\*\*" vk_events.txt 2>/dev/null || bad="$bad, vk_events.txt has $(grep -c "\*\*\*" vk_events.txt) lines with ***"
	unloaded=$(sed -n 's/.*[^0-9]\([0-9][0-9]*\) unused resources of files let go of.*/\1/p' vk_perf.txt 2>/dev/null | tail -1)
	objects=$(sum "objects of the game's device")
	memory=$(sum "MB of its memory")
	shared=$(sum "MB of that the memory of textures")
	references=$(sum "references to objects")
	[ "${unloaded:-0}" -gt 0 ] || bad="$bad, no unused resource of a file was let go of"
	[ "$objects" -gt 0 ] || bad="$bad, no object of the game's device was destroyed once the lock was let go of"
	[ "$references" -gt 0 ] || bad="$bad, no reference to an object of the D3D12 device was let go of once the lock was"
	case $what in
	own*) [ "$shared" = 0 ] || bad="$bad, $shared MB of memory the two devices share destroyed with vk_share_textures = 0" ;;
	*) [ "$shared" -gt 0 ] || bad="$bad, no memory the two devices share was destroyed" ;;
	esac
	if [ -z "$bad" ]; then
		echo "pass  churn $what: $got, ${unloaded} resources of files let go of; destroyed once the lock was let go of: $objects objects of the game's device, $memory MB of its memory ($shared MB of textures the D3D12 device has), $references references of the D3D12 device"
	else
		echo "FAIL  churn $what$bad"
		grep "Destroyed once the lock was let go of" vk_perf.txt 2>/dev/null | cut -c1-400 | sed 's/^/        /'
		grep "\*\*\*" vk_events.txt 2>/dev/null | cut -c1-400 | sed 's/^/        /'
		ok=0
	fi
}

for what in ${@:-shared generated own}; do
	case $what in
	shared) run shared "" vk_share_textures=1 ;;
	generated) run "generated, 2 presents by an overlay thread and 3 submissions" "--generated 2 --overlay --submits 3" vk_share_textures=1 ;;
	own) run "own, vk_share_textures = 0" "--generated 2 --overlay --submits 3" vk_share_textures=0 ;;
	*) sed -n '2,20p' "$0"; exit 1 ;;
	esac
done
[ $ok = 1 ] && echo "CHURN OK" || { echo "CHURN FAILED"; exit 1; }
