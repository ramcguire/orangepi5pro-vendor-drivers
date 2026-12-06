# shellcheck shell=sh
# make deb puts this in postinst and prerm, which set env and overlays.
# shellcheck disable=SC2154

# user_overlays [overlay ...]: $env's user_overlays without ours, then these. Another's stay.
user_overlays() {
	keep=
	line=$(sed -n 's/^user_overlays=//p' "$env")
	for x in $line; do
		case " $overlays " in *" $x "*) ;; *) keep="$keep $x" ;; esac
	done
	# Split, which also trims the spaces.
	# shellcheck disable=SC2086
	set -- $keep "$@"
	sed -i '/^user_overlays=/d' "$env"
	[ $# -gt 0 ] || return 0
	[ -z "$(tail -c1 "$env")" ] || echo >> "$env"
	echo "user_overlays=$*" >> "$env"
}
