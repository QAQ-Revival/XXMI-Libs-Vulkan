#!/bin/bash
# merges.sh [same] [faults] [dispatch] [present]: [Rendering] dx12_check_merges, in the run folder setup.sh makes
# (default: all). check.sh and modular.sh run with the key off; this runs the harness with it on and
# reads what vk_events.txt then says of the textures a mod puts together. Exits with 1 when a run
# does not say what it is to.
#   same     case/tests/merges_check.ini, three textures put together in frame 4 and the first and
#            the third again in frame 1000: with the key at 2, at 2 with vk_share_textures = 0, and
#            at 1. Each copy has to have its line, the same right after the copy and 60 and 600
#            frames later; the first also on the game's device, in the memory the two devices share
#            or in an image of its own, and read there as well with the key at 2, then and at
#            the two later steps; the first of
#            frame 1000 the same as that of frame 4, the third told apart by its IniParams. No line
#            with ***.
#   faults   the same with dx12_check_merges_fault at 1 to 4, each of which has one thing differ on
#            purpose: the lines have to name the step, the squares and what they hold then
#   dispatch test_modular_dispatch_state.ini with the key at 1, for 700 frames: the texture it shows
#            the same at every step, the ones it puts together every 8 frames (or twice in one, when
#            [Present] runs again before the frame is counted) the same right after the copy for the
#            first three times and left alone after that. No line with ***.
#   present  case/tests/present_block.ini with the key at 1, for 700 frames: a character that comes
#            into view in frame 40, two modules of which each put a texture together once, in
#            that frame, and clear the variable that asks for it. Each texture has to be put
#            together once, in frame 40 or 41, and shown (the picture), whenever the picture of
#            that frame is presented: at once; late, with the frame boundary kept busy for more
#            than a quarter of a second ($burn), also with 1 and with 3 generated presents, the
#            latter by an overlay thread, and with the frame drawn by 6 submissions; and not at
#            all before the next frame ends (dx12_present_fault = 1). vk_events.txt has to say
#            that the picture came late, or that the frame had none. With dx12_present_fault = 2,
#            which leaves all that as it was before it was looked after, neither texture is to
#            be there with the picture late: the case has to tell. With dx12_trace_variables,
#            vk_events.txt has to have the writes of the two variables and of the two textures,
#            each with the pass of [Present] it is in and what becomes of it after.
here="$(cd "$(dirname "$0")" && pwd)"
cd "$here/run" 2>/dev/null || { echo "no run folder: run setup.sh first"; exit 1; }
grep -q "^;dx12_check_merges *=" d3dx.ini || { echo "d3dx.ini has no dx12_check_merges: run setup.sh again"; exit 1; }

ok=1
restore() {
	[ ! -f d3dx.ini.merges ] || mv -f d3dx.ini.merges d3dx.ini
	cp ../case/tests/test_texture.ini Mods/test.ini
}
trap restore EXIT
trap 'exit 1' INT TERM HUP

# run <label> <case> <frames> <picture the harness is to print> [key=value of [Rendering]...]
run() {
	local name=$2 frames=$3 picture=$4 setting out status
	what=$1
	shift 4
	bad=
	cp "../case/tests/$name.ini" Mods/test.ini || { echo "no $name"; ok=0; return 1; }
	cp d3dx.ini d3dx.ini.merges
	# These cases check direct imports unless the case asks for a copy.
	for setting in vk_share_textures=1 "$@"; do
		sed -i "s/^;\{0,1\}${setting%%=*} *=.*/${setting%%=*} = ${setting#*=}/" d3dx.ini
	done
	rm -f vk_events.txt
	out=$(./harness.exe --frames "$frames" --min-seconds 4 --pool 2>&1); status=$?
	mv -f d3dx.ini.merges d3dx.ini
	[ $status = 0 ] || bad="$bad, exit $status"
	[ "$(echo "$out" | grep "^middle\|^corner" | tr -d '\r' | tr '\n' ' ')" = "$picture" ] || bad="$bad, the picture is not \"$picture\""
}
has() { grep -Eq -- "$1" vk_events.txt 2>/dev/null || bad="$bad, no line like \"$1\""; }
hasnt() { ! grep -Eq -- "$1" vk_events.txt 2>/dev/null || bad="$bad, a line like \"$1\""; }
count() { [ "$(grep -Ec -- "$1" vk_events.txt 2>/dev/null)" = "$2" ] || bad="$bad, not $2 lines like \"$1\""; }
verdict() {
	if [ -z "$bad" ]; then
		echo "pass  $what"
	else
		echo "FAIL  $what$bad"
		grep "Merge check\|\*\*\*   square" vk_events.txt 2>/dev/null | grep -v "Merge checks so far" | cut -c25-360 | sed 's/^/        /'
		ok=0
	fi
}

picture="middle: 120 150 200 255 corner: 120 150 200 255 "
steps='checked, same at \+0/\+60/\+600 frames'
device="on the game's device"
others_same() {
	has "  Merge check 2, \[.*tworesult\].* put together in frame 4 of cs-t40 \[.*twobase\]; .*: $steps, and not given to the game's device yet"
	has "  Merge check 3, \[.*threeresult\].* put together in frame 4 of cs-t40 \[.*threebase\], cs-t41 \[.*threeover\]; .*: $steps, and not given to the game's device yet"
}
again_same() {
	has "  Merge check 4, \[.*oneresult\].* put together in frame 1000 .*, as in frame 4 \(check 1\): $steps and $device"
	has "  Merge check 5, \[.*threeresult\].* put together in frame 1000 .*, not to be compared with frame 4 \(check 3\), from which 0 of its squares differ: IniParams \(x70 0 then and 3 now\) differ: $steps, and not given to the game's device yet"
}

run_same() {
	run "same, dx12_check_merges = 2" merges_check 1700 "$picture" dx12_check_merges=2 || return
	hasnt "\*\*\* .*Merge check"
	has "Merge checks are on \(dx12_check_merges = 2\)"
	has "  Merge check 1, \[.*oneresult\] \(4096 x 2048, format [0-9]+\) put together in frame 4 of cs-t40 \[.*onebase\], cs-t41 \[.*oneover\]; .*: $steps and $device \(given it [0-9]+ frames after, in the memory the two devices share; read there as well, the same; the same when read there again at \+60/\+600\); squares of what was copied that a texture bound has too: 128 as cs-t40"
	others_same
	again_same
	verdict

	run "same, dx12_check_merges = 2 with vk_share_textures = 0" merges_check 1700 "$picture" dx12_check_merges=2 vk_share_textures=0 || return
	hasnt "\*\*\* .*Merge check"
	has "  Merge check 1, \[.*oneresult\].*: $steps and $device \(given it [0-9]+ frames after, copied to an image of its own; read there as well, the same; the same when read there again at \+60/\+600\)"
	others_same
	again_same
	verdict

	run "same, dx12_check_merges = 1" merges_check 1700 "$picture" dx12_check_merges=1 || return
	hasnt "\*\*\* .*Merge check"
	has "  Merge check 1, \[.*oneresult\].*: $steps and $device \(given it [0-9]+ frames after, in the memory the two devices share; not read there: dx12_check_merges is not 2\)"
	others_same
	again_same
	verdict
}

run_faults() {
	# The copy differs from what was copied
	run "fault 1, the copy is not what was copied" merges_check 1700 "$picture" dx12_check_merges=2 dx12_check_merges_fault=1 || return
	has "\*\*\* Merge check 1, \[.*oneresult\].* put together in frame 4: the copy is not what was copied, right after the copy, in 1 of its 128 squares of 256 texels"
	has "\*\*\*   Merge check 1 was put together of: cs-t40 \[.*onebase\], cs-t41 \[.*oneover\]\. IniParams that were not 0: x80=1$"
	has "\*\*\*   square 2,1 \(texels from 512,256\) holds what \[.*oneover\] at cs-t41 has there; the bytes of a texel are 30 50 90 255 on average, and were 120 150 200 255 in what was copied"
	has "\*\*\* Merge check 1, .*: checked, NOT THE SAME at \+0 frames, the same at \+60/\+600 and $device \(.*read there as well, the same; the same when read there again at \+60/\+600\)"
	count "\*\*\*   square " 1
	hasnt "\*\*\* Merge check [2-9]"
	others_same
	again_same
	verdict

	# The copy changes later, with no write of it
	run "fault 2, the copy changes 30 frames later" merges_check 1700 "$picture" dx12_check_merges=2 dx12_check_merges_fault=2 || return
	has "\*\*\* Merge check 1, \[.*oneresult\].*: the copy is not what it was right after it was made, some 60 frames after, [0-9]+ frames after, with no write of it recorded \(written [0-9]+ times then and now\), in 1 of its 128 squares"
	has "\*\*\* Merge check 1, \[.*oneresult\].*: the copy is not what it was right after it was made, some 600 frames after, .*, in 1 of its 128 squares"
	has "\*\*\*   square 3,2 \(texels from 768,512\) holds what \[.*oneover\] at cs-t41 has there; the bytes of a texel are 30 50 90 255 on average, and were 120 150 200 255 right after the copy"
	has "\*\*\* Merge check 1, .*: checked, NOT THE SAME at \+60/\+600 frames, the same at \+0 and $device \(.*; read there as well, the same; the same when read there again at \+60/\+600\)"
	count "\*\*\*   square 3,2 " 2
	count "\*\*\*   square " 2
	hasnt "\*\*\* Merge check [2-9]"
	others_same
	verdict

	# The game's device reads something else
	run "fault 3, the game's device reads zeros in a row of squares" merges_check 1700 "$picture" dx12_check_merges=2 dx12_check_merges_fault=3 || return
	has "\*\*\* Merge check 1, \[.*oneresult\].*: the game's device reads other than the D3D12 device holds of it, [0-9]+ frames after it was put together, in the memory the two devices share, in 16 of its 128 squares"
	has "\*\*\*   square 0,1 \(texels from 0,256\) holds zeros; the bytes of a texel are 0 0 0 0 on average, and were 120 150 200 255 as the D3D12 device holds it"
	has "\*\*\*   square 15,1 \(texels from 3840,256\) holds zeros"
	has "\*\*\* Merge check 1, .*: $steps and $device \(.*; read there as well, AND NOT THE SAME; the same when read there again at \+60/\+600\)"
	count "\*\*\*   square " 16
	hasnt "\*\*\* Merge check [2-9]"
	others_same
	again_same
	verdict

	# The compute shader writes something else of the same textures
	run "fault 4, the same composition comes out other the second time" merges_check 1700 "$picture" dx12_check_merges=2 dx12_check_merges_fault=4 || return
	has "\*\*\* Merge check 4, \[.*oneresult\].* put together in frame 1000: what the compute shader wrote is not what it wrote of the same textures with the same contents and the same IniParams in frame 4 \(check 1\), in 1 of its 128 squares"
	has "\*\*\*   square 5,3 \(texels from 1280,768\) holds what \[.*oneover\] at cs-t41 has there; the bytes of a texel are 30 50 90 255 on average, and were 120 150 200 255 then"
	has "\*\*\*   square 5,3 held what \[.*onebase\] at cs-t40 has there then"
	has "\*\*\* Merge check 4, .*: $steps and $device .*; NOT WHAT THE SAME COMPOSITION CAME TO BEFORE"
	hasnt "\*\*\* Merge check [1-3],"
	has "  Merge check 1, \[.*oneresult\].*: $steps and $device"
	others_same
	verdict
}

run_dispatch() {
	run "dispatch, dx12_check_merges = 1" test_modular_dispatch_state 700 "middle: 0 255 0 255 corner: 120 150 200 255 " dx12_check_merges=1 || return
	hasnt "\*\*\* .*Merge check"
	has "  Merge check [0-9]+, \[.*oneshown\].*: $steps and $device \(given it [0-9]+ frames after, in the memory the two devices share; not read there: dx12_check_merges is not 2\)"
	for result in oneresult tworesult threeresult; do
		count "  Merge check [0-9]+, \[.*$result\].*: checked, same at \+0 frames; it was copied to again in frame [0-9]+, [0-9]+ frames after, and was not looked at from then on" 3
	done
	has "Merge checks so far: .* [1-9][0-9]* of a texture copied to again and again"
	verdict
}

# present_run <label> <burn> <arguments of the harness> [key=value of [Rendering]...]: present_block.ini
# with $burn as given. The picture is left in $shown.
present_run() {
	local burn=$2 arguments=$3 setting out status
	what=$1
	shift 3
	bad=
	cp ../case/tests/present_block.ini Mods/test.ini || { echo "no present_block"; ok=0; return 1; }
	sed -i 's/^global \$burn = .*/global $burn = '"$burn"'/' Mods/test.ini
	cp d3dx.ini d3dx.ini.merges
	for setting in dx12_check_merges=1 "$@"; do
		sed -i "s/^;\{0,1\}${setting%%=*} *=.*/${setting%%=*} = ${setting#*=}/" d3dx.ini
	done
	rm -f vk_events.txt
	out=$(./harness.exe --frames 700 --min-seconds 4 --pool $arguments 2>&1); status=$?
	mv -f d3dx.ini.merges d3dx.ini
	[ $status = 0 ] || bad="$bad, exit $status"
	shown=$(echo "$out" | grep "^middle\|^corner" | tr -d '\r' | tr '\n' ' ')
}

run_present() {
	local shown both="middle: 120 150 200 255 corner: 128 128 128 255 "
	local one='  Merge check [0-9]+, \[resource\\test\\presentblock\\oneresult\]'
	local two='  Merge check [0-9]+, \[resource\\test\\presentblock\\tworesult\]'
	local late='The first picture after the end of the game.s frame 4[01] came [0-9]+ ms after it: \[Present\] is run for it as for one that comes at once'
	local none='The game.s frame 4[01] had no picture presented when the next ended: the [0-9]+ commands \[Present\] had left for one are run without, the first of them \[commandlist\\test\\presentblock\\two\] ps-t90 = null'
	local of='\[Present\] of Test\\PresentBlock, in \[Present\] if \$active >= 1'
	local whole="frame 4[01], the boundary pass, in a block the boundary pass runs whole, $of; it stays"
	local variable='Trace [0-9]+: \$\\test\\presentblock\\recalculate' resource='Trace [0-9]+: \[resource\\test\\presentblock\\'
	# there [the frames two may be put together in]: without a picture that is as the next frame ends
	there() {
		[ "$shown" = "$both" ] || bad="$bad, the picture is not \"$both\" but \"$shown\""
		hasnt "\*\*\* .*Merge check"
		count "$one" 1
		count "$two" 1
		has "$one .* put together in frame 4[01] of cs-t40 \[.*onebase\], cs-t41 \[.*oneover\]; .*: $steps and $device"
		has "$two .* put together in frame ${1:-4[01]} of cs-t40 \[.*twobase\]; .*: $steps and $device"
	}

	present_run "present, the picture at once" 0 "" || return
	there
	hasnt "$late"
	verdict

	present_run "present, the picture late" 1 "" || return
	there
	has "$late"
	verdict

	present_run "present, the picture late, 1 generated present" 1 "--generated 1" || return
	there
	has "$late"
	verdict

	present_run "present, the picture late, 3 generated presents by an overlay thread" 1 "--generated 3 --overlay" || return
	there
	has "$late"
	verdict

	present_run "present, the picture late, a frame of 6 submissions" 1 "--submits 6" || return
	there
	has "$late"
	verdict

	present_run "present, no picture before the next frame ends (dx12_present_fault = 1)" 0 "" dx12_present_fault=1 || return
	there "4[12]"
	has "$none"
	verdict

	present_run "present, no picture before the next frame ends, 3 generated presents" 0 "--generated 3" dx12_present_fault=1 || return
	there "4[12]"
	has "$none"
	verdict

	# What was lost before: the variables are cleared, the textures are not there
	present_run "present, the picture late as it was left before (dx12_present_fault = 2): neither texture" 1 "" dx12_present_fault=2 || return
	[ "$shown" != "$both" ] || bad="$bad, the picture is \"$both\" all the same"
	hasnt "$one"
	hasnt "$two"
	hasnt "$late"
	verdict

	present_run "present, the picture late, with dx12_trace_variables" 1 "" "dx12_trace_variables=recalculate|result" || return
	there
	has 'Variables and custom resources whose names have "recalculate\|result" are traced'
	has "${resource}oneresult\] assigned a resource \(the one it has\), it held null \(a resource is kept for it\), $whole"
	count "${variable}one written, 1 -> 0, $whole" 1
	count "${variable}two written, 1 -> 0, frame 4[01], the boundary pass, $of; it stays" 1
	has "${variable}two set apart from any command, 0 -> 1, frame 4[01]: as at the boundary of the game.s frame, for \[Present\] to run for a picture"
	has "${resource}tworesult\] assigned a resource \(the one it has\), it held null \(a resource is kept for it\), frame 4[01], the presentation pass, the first picture of the frame, by a command only the pictures run, $of; it is kept when the run is over"
	has "${variable}two written, 1 -> 0, frame 4[01], the presentation pass, the first picture of the frame, $of; it is put back when the run is over"
	has "${resource}tworesult\] set apart from any command, from null \(a resource is kept for it\) to a resource, frame 4[01]: as a command that only the pictures run left it in \[Present\] for the first picture of the frame, which is kept"
	verdict
}

for what in ${@:-same faults dispatch present}; do
	case $what in
	same) run_same ;;
	faults) run_faults ;;
	dispatch) run_dispatch ;;
	present) run_present ;;
	*) sed -n '2,32p' "$0"; exit 1 ;;
	esac
done
[ $ok = 1 ] && echo "MERGES OK" || { echo "MERGES FAILED"; exit 1; }
