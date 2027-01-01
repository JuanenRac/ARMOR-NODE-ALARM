#!/usr/bin/env python3
# ARMOR-NODE-ALARM - guard on what only the firmware does (nothing is compiled, the sources are read):
#   1. the three requests on users ask for the password again (sensitive_gate);
#   2. a save of the settings is refused while the alarm is armed or ringing when it changes what keeps the house;
#   3. users that are stored but cannot be read do not leave the node as a new one with the alarm off;
#   4. the help of the button that downloads the settings does not say the passwords are left out.
# Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def body(text: str, signature: str) -> str:
    start = text.find(signature)
    if start < 0:
        return ""
    return text[start:text.find("\n}\n", start)]


def main() -> int:
    def read(relative: str) -> str:
        return (ROOT / relative).read_text(encoding="utf-8")

    problems: list[str] = []
    server = read("main/web_server.cpp")
    for handler in ("post_user", "put_user", "delete_user"):
        if "sensitive_gate(r, who)" not in body(server, f"esp_err_t {handler}("):
            problems.append(f"main/web_server.cpp: {handler} changes the users without sensitive_gate")
    save = body(read("main/api_shared.cpp"), "PutResult put_config(")
    if not re.search(r"guarding\(\)\s*&&\s*config::touches_the_alarm", save):
        problems.append("main/api_shared.cpp: put_config saves while the alarm is armed without looking at what changes")
    elif save.find("touches_the_alarm") > save.find("save_settings"):
        problems.append("main/api_shared.cpp: put_config looks at the armed alarm after saving")
    main_source = read("main/app_main.cpp")
    if "users_damaged" not in main_source or "users_empty() && !users_damaged" not in main_source:
        problems.append("main/app_main.cpp: users that cannot be read leave the node as a new one, with the alarm off")
    row = re.search(r"^\s*tip_exportConfig: \[(.*)\],$", read("panel/text.js"), re.M)
    if row is None or "Passwords are not included" in row.group(1) or "are included" not in row.group(1):
        problems.append("panel/text.js: tip_exportConfig does not say that the passwords are in the file")
    if problems:
        print("ARMED_GUARD=FAIL")
        for problem in problems:
            print("  " + problem)
        return 1
    print("ARMED_GUARD=PASS users ask for the password, an armed panel keeps its settings, unreadable users keep the alarm on, the export says what it holds")
    return 0


if __name__ == "__main__":
    sys.exit(main())
