# Sourced by check.sh and modular.sh, in the run folder.
# ini_keys on|off <case ini>: the keys of d3dx.ini that a case asks for with lines "; ini: key = value" (a key as the
# d3dx.ini of the package has it commented out, with the value to run with) turned on for its run, and commented out again after it.
ini_keys() {
	local key
	while read -r key; do
		[ -n "$key" ] || continue
		if [ "$1" = on ]; then sed -i "s/^;$key/$key/" d3dx.ini; else sed -i "s/^$key/;$key/" d3dx.ini; fi
	done < <(sed -n 's/^; ini: //p' "$2" | tr -d '\r')
}
