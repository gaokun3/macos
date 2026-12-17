"""One list of physical generations shared by deployment and journal decoding."""

RELEASES = (
    "D31",
    "D31.1",
    "D32",
    "D32.1",
    "D33",
    "D33.1",
    "D33.2",
    "D33.3",
    "D33.4",
    "D34",
    "D34.1",
    "D34.2",
    "D34.3",
)
STABLE = "D34.3"
STARTS = {f"Gaokun3 {v} macOS 27.3 26C5035r".encode(): v for v in RELEASES}
HEADERS = tuple(f"Gaokun3 {v} ".encode() for v in RELEASES)
HUD_STARTS = tuple(f"{v} root=".encode() for v in RELEASES)
