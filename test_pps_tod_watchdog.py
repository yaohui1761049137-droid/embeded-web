"""Run the PPS/TOD watchdog against simulated status and time, without services."""

import os
from pathlib import Path
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory


def fake_command(directory, name, body):
    path = directory / name
    path.write_text('#!/bin/sh\nset -eu\n' + body, encoding='ascii')
    path.chmod(0o755)


def test_watchdog(watchdog):
    with TemporaryDirectory(prefix='pps-tod-watchdog-test-') as temporary:
        directory = Path(temporary)
        commands = directory / 'bin'
        commands.mkdir()
        configuration = directory / 'watchdog.conf'
        configuration.write_text(
            'GOOD_WINDOW=2\nSTALE_MAX=1\nRESTART_COOLDOWN=4\nMAX_RESTARTS=1\n'
            'OBSERVE_GRACE=3\nSTART_GRACE=0\nALERT_INTERVAL=2\nLOG_MAX_KB=0\n'
            'NTP_GUARD=1\n', encoding='ascii',
        )
        acl = directory / 'legacy-acl.conf'
        acl.write_text('allow 192.0.2.42\n', encoding='ascii')
        (directory / 'tick').write_text('10000\n', encoding='ascii')
        status = directory / 'status'
        status.write_text('good=1\nlast_good_age_s=0\nfix=0\n', encoding='ascii')
        os.utime(status, (10000, 10000))
        fixture_script = directory / 'watchdog.sh'
        fixture_script.write_bytes(watchdog.read_bytes().replace(b'\r\n', b'\n'))

        fake_command(commands, 'date', '''
case "${1:-}" in
    +%s) cat "$FIXTURE/tick" ;;
    *) printf '2000-01-01 00:00:00\\n' ;;
esac
''')
        fake_command(commands, 'systemctl', 'printf "%s\\n" "$*" >> "$FIXTURE/systemctl"\n')
        fake_command(commands, 'chronyc', 'printf "%s\\n" "$*" >> "$FIXTURE/chronyc"\n')
        fake_command(commands, 'sleep', '''
tick=$(cat "$FIXTURE/tick")
mode=$(sed -n 's/^mode=//p' "$PPS_TOD_STATE")
printf '%s %s\\n' "$tick" "$mode" >> "$FIXTURE/trace"
if [ "$tick" -ge 10013 ]; then
    kill -TERM "$PPID"
    exit 0
fi
tick=$((tick + 1))
printf '%s\\n' "$tick" > "$FIXTURE/tick"
case "$tick" in
    10001)
        printf 'good=0\\nlast_good_age_s=999\\n' > "$PPS_TOD_STATUS"
        touch -d "@$tick" "$PPS_TOD_STATUS"
        ;;
    10008)
        printf 'good=1\\nlast_good_age_s=0\\nfix=0\\n' > "$PPS_TOD_STATUS"
        touch -d "@$tick" "$PPS_TOD_STATUS"
        ;;
    10009) rm -f "$PPS_TOD_STATUS" ;;
esac
''')
        env = {
            **os.environ,
            'PATH': f'{commands}{os.pathsep}{os.environ["PATH"]}',
            'FIXTURE': str(directory),
            'PPS_TOD_STATUS': str(status),
            'PPS_TOD_STATE': str(directory / 'watchdog.state'),
            'PPS_TOD_WATCHDOG_LOG': str(directory / 'watchdog.log'),
            'PPS_TOD_WATCHDOG_CONF': str(configuration),
            'CHRONY_ACL_CONF': str(acl),
        }
        run = subprocess.run(['sh', str(fixture_script)], env=env, capture_output=True, text=True, timeout=10)
        assert run.returncode == -signal.SIGTERM, (run.returncode, run.stdout, run.stderr)
        trace = dict(line.split() for line in (directory / 'trace').read_text().splitlines())
        for tick, mode in {'10000': 'OK', '10003': 'RECOVERING', '10006': 'DEGRADED',
                           '10008': 'OK', '10011': 'DEGRADED'}.items():
            assert trace[tick] == mode, (tick, trace)
        calls = (directory / 'systemctl').read_text().splitlines()
        assert calls == ['restart pps_tod'], calls
        assert not (directory / 'chronyc').exists(), 'Watchdog called Chrony during a state transition'
        state = (directory / 'watchdog.state').read_text()
        log = (directory / 'watchdog.log').read_text()
        assert 'ntp_serving=' not in state
        assert 'DEGRADED: still no GOOD sample' in log
        assert 'recovered: GOOD samples flowing again' in log
        assert 'MAX_RESTARTS (1 within 1h)' in log


if __name__ == '__main__':
    script = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).with_name('pps_tod') / 'pps_tod_watchdog.sh'
    test_watchdog(script.resolve())
    print('Watchdog OK, recovery, degradation and restart limit passed; zero Chrony commands.')
