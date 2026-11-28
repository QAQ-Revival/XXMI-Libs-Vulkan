#!/bin/bash
# rabbitfx.sh <RabbitFX.ini | RabbitFX.vkini> [case...]: the RabbitFX cases of rabbitfx/make_cases.py
# one by one in the run folder setup.sh makes, with the RabbitFX.vkini that tools/rabbitfx/build_vkini.py
# makes of the RabbitFX.ini given (the one of the mod, which is not in the repository), or with the
# .vkini given as it is (one made before, for a DLL against a vkini of another edition). Each case is
# drawn with a pixel shader of rabbitfx/ in place of ps.spv. A case has to exit with 0, to have no line
# that starts with *** in vk_report.txt and no warning of RabbitFX in d3d11_log.txt, and the middle
# pixel of the case it names, if it names one; cases that name none are the ones to compare with
# those of another DLL or vkini (diff the output). Prints the middle pixel of each case. Exits with 1
# when one fails. CHECK_FRAMES, CHECK_SECONDS as for check.sh; RABBITFX_RUN=ref for the ref folder.
here="$(cd "$(dirname "$0")" && pwd)"
source=$1
shift
[ -f "$source" ] || { echo "usage: rabbitfx.sh <RabbitFX.ini | RabbitFX.vkini> [case...]"; exit 1; }
cd "$here/${RABBITFX_RUN:-run}" 2>/dev/null || { echo "no ${RABBITFX_RUN:-run} folder: run setup.sh first"; exit 1; }

cleanup() {
	rm -rf Mods/RabbitFX rabbitfx_cases Mods/rfx_*.dds Mods/rfx_bridge_stub.ini
	cp ../bin/ps.spv ps.spv
	cp ../case/tests/test_texture.ini Mods/test.ini
}
trap cleanup EXIT

mkdir -p Mods/RabbitFX || exit 1
case $source in
*.vkini) cp "$source" Mods/RabbitFX/RabbitFX.vkini || exit 1 ;;
*) python -I ../../../rabbitfx/build_vkini.py "$source" Mods/RabbitFX/RabbitFX.vkini >/dev/null || exit 1 ;;
esac
declare -A shader want middle
while read -r name ps of; do
	shader[$name]=$ps
	want[$name]=$of
	order+=("$name")
done < <(python -I ../rabbitfx/make_cases.py . | tr -d '\r')
[ $# -gt 0 ] && order=("$@")

ok=1
for name in "${order[@]}"; do
	[ -n "${shader[$name]}" ] || { echo "no case $name"; ok=0; continue; }
	cp "../bin/rabbitfx_${shader[$name]}.spv" ps.spv || { ok=0; continue; }
	cp "rabbitfx_cases/$name.ini" Mods/test.ini || { ok=0; continue; }
	rm -f vk_report.txt
	frames=${CHECK_FRAMES:-60}
	# The counts of the report are of frame 300
	[ $name = standin ] && [ $frames -lt 310 ] && frames=310
	out=$(./harness.exe --frames "$frames" --min-seconds "${CHECK_SECONDS:-0.5}" 2>&1); status=$?
	middle[$name]=$(echo "$out" | grep '^middle' | head -1)
	bad=
	[ $status = 0 ] || bad="$bad, exit $status"
	[ -n "${middle[$name]}" ] || bad="$bad, no picture"
	! grep -q '^\*\*\*' vk_report.txt 2>/dev/null || bad="$bad, vk_report.txt has notes of failed draws"
	grep -i 'rabbitfx' d3d11_log.txt | grep -qiE 'warning|unrecognised|unbalanced|no value|not found|vk_material_textures needs' \
		&& bad="$bad, d3d11_log.txt has warnings of RabbitFX"
	of=${want[$name]}
	if [ "$of" != - ]; then
		[ -n "${middle[$of]}" ] || bad="$bad, $of not drawn before it"
		[ "${middle[$name]}" = "${middle[$of]}" ] || bad="$bad, not the middle pixel of $of (${middle[$of]})"
	fi
	if [ $name = standin ]; then
		# The BC5 texture's format is taken for the stand-in's, and what the registers are put on
		# never changes
		grep -Eq 'stand-ins of the game.s taken as the format there before [1-9]' vk_report.txt \
			|| bad="$bad, vk_report.txt does not say a stand-in was taken as before"
		grep -Eq 'what a shader.s registers are put on changed [1-9]' vk_report.txt \
			&& bad="$bad, vk_report.txt says what the registers are put on changed"
		grep -Eq '^Mods: material textures of [0-9a-f]+ \(frame [0-9]+\) with stand-ins: t0:s1b2 29/4/[0-9a-f]+ taken as 83; ib f9cebfae .*texture_overrides=\[TextureOverride.*HarnessRegion\]' vk_report.txt \
			|| bad="$bad, vk_report.txt has no line of the stand-in with the draw it was for"
	fi
	if [ -z "$bad" ]; then
		label=; [ "$of" != - ] && label=" as $of"
		echo "pass  $name (${shader[$name]}): ${middle[$name]}$label"
	else
		echo "FAIL  $name (${shader[$name]})${bad}: ${middle[$name]}"
		grep '^\*\*\*\|^Mods: material\|^  Textures of materials' vk_report.txt 2>/dev/null | cut -c1-300 | sed 's/^/        /'
		ok=0
	fi
done
[ $ok = 1 ] && echo "RABBITFX OK" || { echo "RABBITFX FAILED"; exit 1; }
