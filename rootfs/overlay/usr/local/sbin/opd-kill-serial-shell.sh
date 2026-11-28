#!/bin/sh
# Kill only the initramfs serial-console shell(s) so systemd shutdown does not
# wait 90 s for an interactive `sh` that ignores SIGTERM.  Never touches PID 1.
dry=0
[ "$1" = "--dry-run" ] && dry=1
for p in /proc/[0-9]*; do
	pid=${p#/proc/}
	[ "$pid" = 1 ] && continue
	cg=$(cat "$p/cgroup" 2>/dev/null) || continue
	case "$cg" in *init.scope*) ;; *) continue ;; esac
	cmd=$(tr '\0' ' ' < "$p/cmdline" 2>/dev/null)
	case "$cmd" in
	"/bin/sh -i "*|"/bin/busybox sh /init "*)
		if [ "$dry" = 1 ]; then
			echo "would kill $pid: $cmd"
		else
			kill -9 "$pid" 2>/dev/null
		fi
		;;
	esac
done
exit 0
