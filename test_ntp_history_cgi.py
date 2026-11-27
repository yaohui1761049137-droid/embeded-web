"""Exercise history through the authenticated CGI using the writer's fixture."""

import calendar
import datetime as dt
import ipaddress
import json
import os
import pathlib
import subprocess
import sys
import time
import urllib.parse


def test_history(cgi, session_db, cookie, history):
    today = dt.datetime.now(dt.timezone(dt.timedelta(hours=8))).date()
    yesterday = today - dt.timedelta(days=1)
    snapshot = history.with_suffix(".json")
    snapshot.write_text(
        json.dumps({"ts": int(time.time()), "history": {
            "state": "degraded", "dropped": 2, "interval": 1,
        }}, separators=(",", ":")), encoding="utf-8",
    )

    def query(auth=True, method="GET", **filters):
        params = {"action": "history", "from": yesterday, "to": today, **filters}
        env = {**os.environ, "DB_PATH": str(session_db), "HTTP_COOKIE": cookie if auth else "",
               "REQUEST_METHOD": method, "QUERY_STRING": urllib.parse.urlencode(params),
               "NTP_HISTORY_DB": str(history), "NTPMON_NIC_FILE": str(snapshot)}
        output = subprocess.check_output([str(cgi)], env=env, text=True)
        return json.loads(output.split("\n\n", 1)[1])

    assert query(auth=False)["status"] == "error"
    assert query(method="POST")["status"] == "error"
    assert query(ip="10.0")["status"] == "error"
    assert query(**{"from": "2026-02-29"})["status"] == "error"
    assert query(page=0)["status"] == "error"
    assert query(ip="10.9.9.9")["total"] == 0

    ips = []
    for page in range(1, 21):
        reply = query(nic="eth0", page=page)
        assert (reply["total"], reply["page"], reply["page_size"]) == (1000, page, 50)
        assert abs(reply["server_ts"] - time.time()) < 10
        assert reply["history_state"] == "degraded" and reply["dropped"] == 2
        assert reply["interfaces"] == ["eth0", "eth1"]
        ips.extend(row["ip"] for row in reply["rows"])
    assert ips == [str(ipaddress.IPv4Address(0x0A000000 + i)) for i in range(1, 1001)]
    rows = query(ip="10.0.0.1")["rows"]
    assert [(row["nic"], row["requests"]) for row in rows] == [("eth0", 4), ("eth1", 1)]
    midnight = calendar.timegm(today.timetuple()) - 8 * 3600
    assert (rows[0]["first_seen"], rows[0]["last_seen"]) == (midnight - 1, midnight + 40)
    snapshot.unlink()
    assert query(ip="10.0.0.1")["history_state"] == "stopped"
    print("NTP history CGI: access, filters, 1000 clients, time range and health passed")


if __name__ == "__main__":
    test_history(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3], pathlib.Path(sys.argv[4]))
