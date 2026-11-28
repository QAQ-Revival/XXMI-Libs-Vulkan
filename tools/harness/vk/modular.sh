#!/bin/bash
# modular.sh [test_modular_*...]: the modular cases (case/tests/test_modular_*.ini) one by one, in the
# run folder setup.sh makes, with what check.sh tests leaves out: what vk_report.txt says. A case has
# to match its .want (the pixels of the picture; B G R A), to have no line that starts with ***
# in vk_report.txt, which is where the DLL notes that a draw of a mod could not be made (unless
# the case says which it is to have), and to have the lines of report_has in the report. Prints
# the picture, and those lines for a case that fails. Exits with 1 when one fails.
#   CHECK_FRAMES, CHECK_SECONDS as for check.sh. A case that looks at the report of frame 300 runs 310 frames.
here="$(cd "$(dirname "$0")" && pwd)"
cd "$here/run" 2>/dev/null || { echo "no run folder: run setup.sh first"; exit 1; }

ok=1
names=("$@")
[ ${#names[@]} = 0 ] && names=($(cd ../case/tests && ls test_modular_*.ini | sed 's/\.ini$//'))
for name in "${names[@]}"; do
	frames=${CHECK_FRAMES:-60}
	notes_are=
	report_has=()
	case $name in
	test_modular_ownvs)
		# A vertex shader of the mod alone is left out, the draw is made with the game's
		frames=310
		report_has=("Mods: a mod's vertex shader is not used for the game's draw"
			"Draws of mods that set a vertex shader of their own and were made with the game's: [1-9]")
		;;
	test_modular_ownvs_null)
		# Any other shader of the mod, or one that is unbound, gives the scope up
		frames=310
		notes_are='the mod draws with a shader of its own'
		report_has=("Mod draw not made x[1-9][0-9]*: reason=the mod draws with a shader of its own \| ib=f9cebfae first_index=0 index_count=6 .*texture_overrides=\[TextureOverride.Test.ModularOwnVSNull.HarnessBody\]")
		;;
	esac
	[ "${CHECK_FRAMES:-60}" -gt "$frames" ] && frames=${CHECK_FRAMES}
	cp "../case/tests/$name.ini" Mods/test.ini || { echo "no $name"; ok=0; continue; }
	rm -f vk_report.txt
	out=$(./harness.exe --frames "$frames" --min-seconds "${CHECK_SECONDS:-0.5}" --pool 2>&1); status=$?
	picture=$(echo "$out" | grep "^middle\|^corner\|^FAILED" | tr '\n' ' ')
	notes=$(grep '^\*\*\*' vk_report.txt 2>/dev/null)
	bad=
	[ $status = 0 ] || bad="exit $status"
	grep -Eqf "../case/tests/$name.want" <<<"$picture" || bad="$bad, the picture is not the .want's"
	if [ -z "$notes_are" ]; then
		[ -z "$notes" ] || bad="$bad, vk_report.txt has notes of failed draws"
	else
		grep -Eq "$notes_are" <<<"$notes" || bad="$bad, vk_report.txt does not note \"$notes_are\""
	fi
	for line in "${report_has[@]}"; do
		grep -Eq "$line" vk_report.txt 2>/dev/null || bad="$bad, vk_report.txt has no line like \"$line\""
	done
	if [ -z "$bad" ]; then
		echo "pass  $name: $picture"
	else
		echo "FAIL  $name${bad}: $picture"
		grep '^\*\*\*\|^Mods: a mod.s vertex shader\|^  Mod draw not made\|^  Draws of mods' vk_report.txt 2>/dev/null | cut -c1-300 | sed 's/^/        /'
		ok=0
	fi
done
cp ../case/tests/test_texture.ini Mods/test.ini
[ $ok = 1 ] && echo "MODULAR OK" || { echo "MODULAR FAILED"; exit 1; }
