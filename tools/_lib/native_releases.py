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
    "D34.4",
    "D34.5",
    "D35",
    "D35.1",
    "D36",
    "D36.1",
    "D36.2",
    "D36.3",
    "D37",
    "D38",
    "D39",
)
STABLE = "D39"
UNIFIED = {"D37", "D38", STABLE}
STARTS = {f"Gaokun3 {v} macOS 27.3 26C5035r".encode(): v for v in RELEASES}
HEADERS = tuple(f"Gaokun3 {v} ".encode() for v in RELEASES)
HUD_STARTS = tuple(f"{v} root=".encode() for v in RELEASES)

VARIANTS = {
    "stable": STABLE,
    "display-irq": "D34.4",
    "triple": "D34.5",
    "digitizer": "D35",
    "spi": "D35.1",
    "usb-survey": "D36",
    "usb-ordered": "D36.1",
    "usb-budget": "D36.2",
    "usb-report": "D36.3",
}
ORDERED_SMP = {"stable", "usb-ordered", "usb-budget", "usb-report"}
BUFFERED_USB = {"stable", "usb-report"}
USB_SURVEYS = {"usb-survey", *ORDERED_SMP}

STARTS[b"Gaokun3 D39 macOS 27.3 26C62"] = "D39"
