#!/bin/bash
# modular.sh [test_modular_*...]: the modular cases (case/tests/test_modular_*.ini) one by one, in the
# run folder setup.sh makes, with what check.sh tests leaves out: what vk_report.txt says. A case has
# to match its .want (the pixels of the picture; B G R A), to have no line that starts with ***
# in vk_report.txt, which is where the DLL notes that a draw of a mod could not be made (unless
# the case says which it is to have), and to have the lines of report_has in the report. Prints
# the picture, and those lines for a case that fails. Exits with 1 when one fails.
#   CHECK_FRAMES, CHECK_SECONDS as for check.sh. A case that looks at the report of frame 300 runs 310 frames.
#   A case that needs a setting of d3dx.ini other than its default has the commented line of the key
#   (ini_on) turned on for its run, and the lines log_has says d3d11_log.txt has.
here="$(cd "$(dirname "$0")" && pwd)"
cd "$here/run" 2>/dev/null || { echo "no run folder: run setup.sh first"; exit 1; }

ok=1
names=("$@")
[ ${#names[@]} = 0 ] && names=($(cd ../case/tests && ls test_modular_*.ini | sed 's/\.ini$//'))
for name in "${names[@]}"; do
	frames=${CHECK_FRAMES:-60}
	notes_are=
	report_has=()
	ini_on=()
	log_has=()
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
	test_modular_vbregion)
		# The hash of the region of the game's vb2 (4 vertices from the base vertex of 5, 48 bytes of a stream
		# bound at an offset, which makes 1056768 from the start of the buffer) is taken, and found as it was
		# in the frames after the first. The report has what the mod can set against its LODIdentity.ini
		frames=310
		report_has=("Mods: vb2 region hash 6b2f42af, a stride of 12, 48 bytes from 1056768 of the buffer, of a draw of the index buffer region hash f9cebfae"
			"Regions of vertex buffers of the game hashed for mods: hashed [1-9][0-9]*, found as they were [1-9][0-9]*, not mapped 0"
			"Mods: the index buffer region hash f9cebfae \(first index 0, 6 indices\) is drawn with vb0 stride 16, vb1 stride 16, vb2 stride 12, for \[TextureOverride.Test.ModularVbRegion.HarnessBody\]")
		;;
	test_modular_bindonly|test_modular_bindonly_post)
		# The game's draw is made with what the mod bound for it, in its place: as many
		# draws of mods as draws skipped (the one draw of the frame, or the first of two)
		frames=310
		log_has=("\(vk_draw_bound\): on")
		report_has=("the engine saw [0-9]+ draws and skipped ([1-9][0-9]*), mods drew \1 times of which 0 could not be made"
			"made with what it bound: [1-9][0-9]*, of which 0 could not be"
			"Mods: the game's draw \(ib f9cebfae first index 0, 6 indices, frame [0-9]+\) is made with what a mod bound for it, which neither draws nor skips it: texture_overrides=\[TextureOverride.Mods.test.ini.HarnessRegion\]")
		;;
	test_modular_bindonly_cs|test_modular_bindonly_none|test_modular_bindonly_region)
		# Nothing the game's draw is made with is the mod's: the game's, as it is. Also where the
		# mod binds the game's constant buffer again with a range of all of it
		frames=310
		report_has=("the engine saw [1-9][0-9]* draws and skipped 0, mods drew 0 times"
			"made with what it bound: 0, of which 0 could not be")
		;;
	test_modular_bindonly_part)
		# A range of part of it is another buffer than the game's
		frames=310
		report_has=("the engine saw [0-9]+ draws and skipped ([1-9][0-9]*), mods drew \1 times of which 0 could not be made"
			"made with what it bound: [1-9][0-9]*, of which 0 could not be")
		;;
	test_modular_bindonly_off)
		# The same as test_modular_bindonly, which makes the game's draw with the mod's texture, with
		# vk_draw_bound = 0: the game's draw as it is
		frames=310
		ini_on=("vk_draw_bound = 0")
		report_has=("the engine saw [1-9][0-9]* draws and skipped 0, mods drew 0 times"
			"made with what it bound: 0, of which 0 could not be")
		log_has=("\(vk_draw_bound\): off")
		;;
	test_modular_bindonly_two)
		# The draw of the second section has the first's texture, and is the only one
		frames=310
		report_has=("the engine saw ([1-9][0-9]*) draws and skipped \1, mods drew \1 times of which 0 could not be made"
			"made with what it bound: 0, of which 0 could not be")
		;;
	test_modular_nativevb|test_modular_nativevb_map2)
		# The game's vertex buffer is shown, read for the copy, and drawn with again once the
		# mod has put it back
		frames=310
		report_has=("Vertex buffers of the game: shown [1-9][0-9]* times \([0-9]+ new, [0-9]+ held\), not shown 0; read for a copy [1-9][0-9]* times \(0 could not be\), [1-9][0-9]* KB held for that; set again by draws of mods [1-9]")
		;;
	test_modular_nativevb_refonly)
		# Kept and set back in every draw, never read: a few objects made once, nothing held
		# for contents
		frames=310
		report_has=("Vertex buffers of the game: shown [0-9]{3,} times \([1-9] new, [1-9] held\), not shown 0; read for a copy 0 times \(0 could not be\), 0 KB held for that; set again by draws of mods [0-9]{3,}")
		;;
	test_modular_nativevb_unmapped|test_modular_nativevb_gpufilled)
		# It is not, and the report says why and where
		frames=310
		report_has=("Mods: vb0 is a vertex buffer with a stride of 16, .*NOT SHOWN: the game does not have the memory of the buffer mapped"
			"Vertex buffer not shown x[1-9][0-9]*: reason=vb0 the game does not have the memory of the buffer mapped \| ib=f9cebfae first_index=0 index_count=6 .*texture_overrides=\[TextureOverride.Test.ModularNativeVB.HarnessBody\]")
		;;
	test_modular_nativevb_large)
		# Larger than what a mod is shown
		frames=310
		report_has=("Mods: vb0 is a vertex buffer with a stride of 16, .*NOT SHOWN: it is larger than what is read for a mod"
			"Vertex buffer not shown x[1-9][0-9]*: reason=vb0 it is larger than what is read for a mod \| ib=f9cebfae .*texture_overrides=\[TextureOverride.Test.ModularNativeVB.HarnessBody\]")
		;;
	esac
	[ "${CHECK_FRAMES:-60}" -gt "$frames" ] && frames=${CHECK_FRAMES}
	cp "../case/tests/$name.ini" Mods/test.ini || { echo "no $name"; ok=0; continue; }
	rm -f vk_report.txt d3d11_log.txt
	for key in "${ini_on[@]}"; do sed -i "s/^;$key/$key/" d3dx.ini; done
	out=$(./harness.exe --frames "$frames" --min-seconds "${CHECK_SECONDS:-0.5}" --pool 2>&1); status=$?
	for key in "${ini_on[@]}"; do sed -i "s/^$key/;$key/" d3dx.ini; done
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
	for line in "${log_has[@]}"; do
		grep -Eq "$line" d3d11_log.txt 2>/dev/null || bad="$bad, d3d11_log.txt has no line like \"$line\""
	done
	if [ -z "$bad" ]; then
		echo "pass  $name: $picture"
	else
		echo "FAIL  $name${bad}: $picture"
		grep '^\*\*\*\|^Mods: a mod.s vertex shader\|^  Mod draw not made\|^  Draws of mods\|^Mods: vb[0-9]\|^  Vertex buffer' vk_report.txt 2>/dev/null | cut -c1-300 | sed 's/^/        /'
		ok=0
	fi
done
cp ../case/tests/test_texture.ini Mods/test.ini
[ $ok = 1 ] && echo "MODULAR OK" || { echo "MODULAR FAILED"; exit 1; }
