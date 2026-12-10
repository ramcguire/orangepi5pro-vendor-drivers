# shellcheck shell=sh
# make deb puts this in postinst and prerm, which set env, overlays and retired, and read
# changed.
# shellcheck disable=SC2154,SC2034

# user_overlays [overlay ...]: $env's user_overlays without ours or retired ones, then
# these. Another's stay. Sets changed, and leaves $env alone if the line stays the same.
user_overlays() {
	keep='' changed=''
	line=$(sed -n 's/^user_overlays=//p' "$env")
	for x in $line; do
		case " $overlays $retired " in *" $x "*) ;; *) keep="$keep $x" ;; esac
	done
	# Split, which also trims the spaces.
	# shellcheck disable=SC2086
	set -- $keep "$@"
	# Split again, to compare.
	# shellcheck disable=SC2086,SC2116
	[ "$*" != "$(echo $line)" ] || return 0
	changed=1
	sed -i '/^user_overlays=/d' "$env"
	[ $# -gt 0 ] || return 0
	[ -z "$(tail -c1 "$env")" ] || echo >> "$env"
	echo "user_overlays=$*" >> "$env"
}
