"""Contact URI and notification-lifetime checks for isolated protocol hosts."""
import base64
import html
from pathlib import Path
import struct
from urllib.parse import quote


def run(Host, check):
    for nick, haze in (("alice", False), ("Անի😀", False), ('a+%?&#"<>é', False), ("alice", True)):
        with Host(nick=nick, haze=haze) as host:
            # Keep fixture peer retries separate from notification-only checks.
            host.command("remove"); host.wait("REMOVED")
            profile = Path(host.haze_home.name)/".purple" if haze else Path(host.directory.name)
            saved = {str(path.relative_to(profile)): path.read_bytes()
                     for path in (profile/"barev").rglob("*") if path.is_file()}
            before_state = host.state()
            check(before_state == (0, 0), "contact QR fixture has no active peer streams")

            def show():
                start = len(host.events)
                host.command("my-address"); host.wait("INFO-END")
                events = host.events[start:]

                def value(label):
                    prefix = "INFO "+label+" "
                    return next(html.unescape(base64.b64decode(event[len(prefix):]).decode())
                                for event in events if event.startswith(prefix))

                key = value("Ed25519 public key")
                expected = ("barev://contact/v1/"+quote(nick+"@200::1", safe="-._~")+
                            f"?port={host.port}&key={key}")
                check(value("Contact URI") == expected, "contact QR URI uses the actual listener and public key")
                image = next(base64.b64decode(event.split()[1])
                             for event in events if event.startswith("QR-IMAGE "))
                check(image.startswith(b"\x89PNG\r\n\x1a\n"), "contact QR image is a native PNG")
                width, height = struct.unpack(">II", image[16:24])
                check(width == height and 116 <= width <= 740 and width % 4 == 0,
                      "contact QR PNG has bounded integer module scaling")
                return int(next(event.split()[1] for event in events if event.startswith("QR-ID ")))

            def images():
                host.command("qr-images")
                return int(host.wait("QR-IMAGES ").split()[1])

            first = show(); second = show()
            check(first != second and images() == 2, "repeated notifications retain their own QR images")
            host.command("close-info"); host.wait("INFO-CLOSED")
            check(images() == 1, "closing one notification releases its QR image")
            host.command("close-info"); host.wait("INFO-CLOSED")
            check(images() == 0, "closing both notifications releases both QR images")
            host.command("info-result null"); host.wait("INFO-RESULT-SET")
            show()
            check(images() == 0, "a frontend declining the notification releases the QR image immediately")
            host.command("info-result handle"); host.wait("INFO-RESULT-SET")
            check(host.state() == before_state, "sharing a QR code opens no peer connections")
            after = {str(path.relative_to(profile)): path.read_bytes()
                     for path in (profile/"barev").rglob("*") if path.is_file()}
            check(after == saved, "QR display preserves persistent identities and pins")
            show(); check(images() == 1, "QR image stays valid until account shutdown")
            host.command("disconnect"); host.wait("DISCONNECTED")
            check(images() == 0, "account shutdown releases an open QR notification")
