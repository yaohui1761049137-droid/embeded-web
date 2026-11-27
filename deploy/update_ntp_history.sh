#!/bin/bash
# In-place update for an existing Debian 12 embeded-web installation.
set -Eeuo pipefail
export LC_ALL=C
umask 077

die() { echo "NTP history upgrade: $*" >&2; exit 1; }

[[ $# == 1 && -d $1 && $EUID == 0 ]] ||
    die "usage as root: bash deploy/update_ntp_history.sh SOURCE_DIR"
grep -qx 'ID=debian' /etc/os-release &&
    grep -Eq '^VERSION_ID="?12"?$' /etc/os-release || die "Debian 12 required"

source_dir=$(realpath -- "$1")
unit=ntp-nic-monitor.service
state_db=/var/lib/ntp-client-history/history.sqlite3
monitor=/usr/local/bin/ntp_nic_monitor
dropin=/etc/systemd/system/$unit.d/50-ntp-history.conf
dropin_dir=$(dirname -- "$dropin")
exec 9>/run/lock/embeded-web-ntp-history-upgrade.lock
flock -n 9 || die "another NTP history upgrade is running"

for command in gcc sqlite3 runuser systemctl; do
    command -v "$command" > /dev/null || die "missing command: $command"
done
for service in "$unit" chrony.service lighttpd.service; do
    systemctl is-active --quiet "$service" || die "$service must be active"
done
current_command=$(systemctl show --property=ExecStart --value "$unit")
[[ $current_command == "{ path=$monitor ;"* ]] ||
    die "$unit must use $monitor"

sources=(nts-logo.jpg login.cgi ntpmon.cgi ntp_nic_monitor ntp-history.conf style.css index.html control_panel.html)
targets=(/home/www/nts-logo.jpg /home/www/cgi-bin/login.cgi /home/www/cgi-bin/ntpmon.cgi "$monitor"
    "$dropin" /home/www/style.css /home/www/index.html /home/www/control_panel.html)
modes=(0644 0755 0755 0755 0644 0644 0644 0644)
for target in "${targets[@]}"; do
    [[ $(realpath -m -- "$target") == "$target" && ! -L $target &&
        ( ! -e $target || -f $target ) ]] || die "unexpected install path: $target"
    if [[ $target != "$dropin" ]]; then
        [[ -d $(dirname -- "$target") ]] || die "missing install directory: $target"
    fi
done
[[ -x /home/www/cgi-bin/main.cgi ]] || die "existing embeded-web CGI required"

work=$(mktemp -d /var/tmp/embeded-web-ntp-history.XXXXXXXX)
build=$work/build
backup=$work/backup
mkdir -m 0700 "$build" "$backup"

for asset in index.html style.css control_panel.html nts-logo.jpg; do
    install -m 0644 -- "$source_dir/www/$asset" "$build/$asset"
done
install -m 0644 -- "$source_dir/deploy/ntp-history.conf" "$build/ntp-history.conf"

src=$source_dir/src
gcc -O2 -c -DSQLITE_THREADSAFE=0 "$src/sqlite3.c" -o "$build/sqlite3.o"
gcc -O2 -Wall -pthread -c "$src/ntp_history.c" -o "$build/ntp_history.o"
common=("$src/"{common,auth,gate,users,nmcli,timesync,ntpmon,sha256}.c)
for cgi in login ntpmon; do
    extras=()
    if [[ $cgi == ntpmon ]]; then extras=("$build/ntp_history.o"); fi
    gcc -O2 -Wall "$src/$cgi.cgi.c" "${common[@]}" "${extras[@]}" "$build/sqlite3.o" \
        -pthread -ldl -o "$build/$cgi.cgi"
done
gcc -O2 -Wall -I "$src" "$source_dir/ntp_nic_monitor.c" "$build/ntp_history.o" \
    "$build/sqlite3.o" -pthread -ldl -o "$build/ntp_nic_monitor"

# Save each preimage and document initially absent files before replacing anything.
for target in "${targets[@]}"; do
    if [[ -e $target ]]; then
        mkdir -p -- "$backup$(dirname -- "$target")"
        cp -aT -- "$target" "$backup$target"
        printf 'present\t%s\n' "$target" >> "$backup/files.tsv"
    else
        printf 'absent\t%s\n' "$target" >> "$backup/files.tsv"
    fi
done

touched=()
temporary=
reload_attempted=0
restart_attempted=0
made_dropin_dir=0

rollback() {
    local result=$? target parent restore_failed=0
    trap - EXIT HUP INT TERM
    if (( result != 0 )); then
        echo "Upgrade failed, restoring files from $backup" >&2
        if [[ -n $temporary ]]; then rm -f -- "$temporary" || restore_failed=1; fi
        for target in "${touched[@]}"; do
            if [[ -f $backup$target ]]; then
                parent=$(dirname -- "$target")
                if ! (temporary=$(mktemp "$parent/.embeded-web-restore.XXXXXX") &&
                    trap 'rm -f -- "$temporary"' EXIT &&
                    cp -aT -- "$backup$target" "$temporary" &&
                    mv -fT -- "$temporary" "$target"); then
                    restore_failed=1
                fi
            else
                rm -f -- "$target" || restore_failed=1
            fi
        done
        if (( made_dropin_dir )); then rmdir -- "$dropin_dir" || restore_failed=1; fi
        if (( reload_attempted )); then systemctl daemon-reload || restore_failed=1; fi
        if (( restart_attempted )); then
            systemctl restart "$unit" && systemctl is-active --quiet "$unit" || restore_failed=1
        fi
        if (( restore_failed )); then
            echo "Rollback incomplete. Inspect $backup/files.tsv and systemctl status $unit." >&2
        fi
    fi
    exit "$result"
}
trap rollback EXIT
trap 'exit 130' HUP INT TERM

if [[ ! -d $dropin_dir ]]; then
    install -d -m 0755 -- "$dropin_dir"
    made_dropin_dir=1
fi

for i in "${!targets[@]}"; do
    target=${targets[i]}
    parent=$(dirname -- "$target")
    temporary=$(mktemp "$parent/.embeded-web-new.XXXXXX")
    install -T -o root -g root -m "${modes[i]}" -- "$build/${sources[i]}" "$temporary"
    touched+=("$target")
    mv -fT -- "$temporary" "$target"
    temporary=
done

reload_attempted=1
systemctl daemon-reload
environment=$(systemctl show --property=Environment --value "$unit")
[[ " $environment " == *" NTP_HISTORY_DB=$state_db "* &&
    $(systemctl show --property=Group --value "$unit") == www-data ]] ||
    die "unexpected effective NTP monitor history configuration"

restart_attempted=1
systemctl restart "$unit"

# A stable PID and a readable initialized database confirm the new monitor started.
ready_pid=
schema_check="SELECT count(*) FROM sqlite_master WHERE type='table' AND name='client_days';"
expected=$(printf '1\nok')
for (( attempt=0; attempt<12; attempt++ )); do
    sleep 1
    pid=$(systemctl show --property=MainPID --value "$unit")
    if [[ $pid =~ ^[1-9][0-9]*$ && $(readlink -- "/proc/$pid/exe" 2>/dev/null) == "$monitor" ]] &&
        systemctl is-active --quiet "$unit" &&
        [[ $(runuser -u www-data -- sqlite3 -batch -readonly "$state_db" \
            '.timeout 1000' "$schema_check" 'PRAGMA quick_check;' 2>/dev/null) == "$expected" ]]; then
        if [[ $pid == "$ready_pid" ]]; then
            printf 'NTP history upgrade complete. Backup: %s\n' "$backup"
            exit 0
        fi
        ready_pid=$pid
    else
        ready_pid=
    fi
done
die "$unit did not start with a readable history database"
