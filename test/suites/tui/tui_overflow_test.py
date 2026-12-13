#!/usr/bin/env python3
"""Regressionstest: Eingabezeile und History muessen auch dann sichtbar
bleiben, wenn der Chat den Bildschirm ueberfuellt (Overflow).

Frueher wurde bei ueberlaufendem Chat die Eingabezeile nicht gerendert
(off-by-one im Layout) - der Nutzer sah nur den Cursor, und per Pfeil
hervolgter Text war unsichtbar, obwohl Enter ihn trotzdem absendete.
"""
import sys

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 10  # kleiner Terminal -> Chat laeuft ueber


def main() -> int:
    checks = Checks()
    with Server("mock_server.py") as url:
        with TuiApp("llama-tui", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(0.7)
            # genug Nachrichten, damit der Chat-Bereich ueberlaeuft
            for _ in range(5):
                tui.send_line("Hallo")
                tui.pump(1.2)

            # tippen: muss in der Eingabezeile sichtbar sein
            tui.send("TESTME")
            tui.pump(0.4)
            checks.expect_in("Eingabe sichtbar bei Overflow", "> TESTME", tui.text)

            # History: Pfeil hoch -> letzter Input muss sichtbar sein
            tui.send("\x1b[A")
            tui.pump(0.4)
            checks.expect_in("History sichtbar bei Overflow", "> Hallo", tui.text)

            # Overflow-Marker muss erscheinen
            checks.expect_in("Overflow-Marker sichtbar",
                             "older messages above", tui.text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())