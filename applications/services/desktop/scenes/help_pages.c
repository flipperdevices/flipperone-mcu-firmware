#include "help_pages.h"
#include <assets.h>

#define PARAGRAPH(t) {.type = TextPageBlockParagraph, .text = (t)}
#define EMPTY_LINE   PARAGRAPH("")
#define LINE(s)      {.type = TextPageBlockLine, .spans = (s), .span_count = COUNT_OF(s)}
#define BLOCKS(b)    .blocks = (b), .block_count = COUNT_OF(b)

static const TextPageSpan quick_start_power[] = {
    {.text = "To start Linux, press this"},
    {.image = &help_power_button, .image_y = -3},
    {.text = "button."},
};

static const TextPageBlock quick_start_blocks[] = {
    PARAGRAPH("Flipper One is Portable Linux Computer."),
    PARAGRAPH("It has different Operation Modes."),
    EMPTY_LINE,
    PARAGRAPH(
        "Now you are in MCU Mode. Only basic functions are\n"
        "available: Power Bank and Power Delivery tester."),
    EMPTY_LINE,
    LINE(quick_start_power),
};

const TextPageContent help_quick_start = {
    .title = "Flipper One - Help",
    .heading = "Quick start",
    BLOCKS(quick_start_blocks),
};

// Ports

#define PORTS_TITLE "Flipper One - Help > Ports"

static const TextPageBlock usb_c1_blocks[] = {
    PARAGRAPH(
        "This is main USB port. You can charge device through\n"
        "it or it can power your devices, like power bank do.\n"
        "In Linux Mode this port can be USB Ethernet,\n"
        "DisplayPort or USB data. Plug your devices into\n"
        "USB-C1, or connect Flipper One USB-C1 to another\n"
        "host."),
    EMPTY_LINE,
    PARAGRAPH(
        "Use USB-C1 to flash MCU firmware and for Maskrom\n"
        "mode."),
};

static const TextPageBlock usb_a_blocks[] = {
    PARAGRAPH(
        "It can power your devices from this port 5V 3A max.\n"
        "In Linux Mode, plug in your USB devices: drives,\n"
        "keyboards, adapters and etc."),
};

static const TextPageBlock hdmi_blocks[] = {
    PARAGRAPH(
        "Plug in your screen or TV to get the picture\n"
        "up to 4K @ 120Hz."),
};

static const TextPageSpan eth_router[] = {
    {.text = "configurations are available in the"},
    {.image = &help_router_icon},
    {.text = "Router profile."},
};

static const TextPageBlock eth_blocks[] = {
    PARAGRAPH(
        "1 Gbps Ethernet ports. By default, ETH0 is WAN and\n"
        "ETH1 is LAN, bridged with Wi-Fi. More port"),
    LINE(eth_router),
};

static const TextPageBlock m2_blocks[] = {
    PARAGRAPH(
        "Hidden behind the Back Plate. Use screwdriver to instal\n"
        "M.2 expansion modules: cellular modems, Wi-Fi, SDR,\n"
        "NVMe SSDs, GNSS modules, AI accelerators, and other\n"
        "M.2 modules."),
    EMPTY_LINE,
    PARAGRAPH(
        "Key B, Supported sizes: 2230(via extender), 2242,\n"
        "3042, 3052"),
    EMPTY_LINE,
    PARAGRAPH("It also has: PCIe 2.1 x1, USB 2.0, USB 3.1, SATA3, Serial Audio, UART, I2C, SIM card + eSIM"),
};

static const TextPageBlock nano_sim_blocks[] = {
    PARAGRAPH("Works only with a modem in the M.2 slot."),
};

static const TextPageBlock audio_blocks[] = {
    PARAGRAPH("Plug in a TRRS headset to use headphones with a mic."),
};

static const char* const ports_labels[] = {
    "USB-C1",
    "USB-A and USB-C2",
    "HDMI",
    "ETH0 and ETH1",
    "M.2",
    "Nano SIM",
    "3.5 Audio",
};

static const TextPageContent ports_pages[] = {
    {.title = PORTS_TITLE, .heading = "USB-C1", BLOCKS(usb_c1_blocks)},
    {.title = PORTS_TITLE, .heading = "USB-A and USB-C2", BLOCKS(usb_a_blocks)},
    {.title = PORTS_TITLE, .heading = "HDMI", BLOCKS(hdmi_blocks)},
    {.title = PORTS_TITLE, .heading = "ETH0 and ETH1", BLOCKS(eth_blocks)},
    {.title = PORTS_TITLE, .heading = "M.2", BLOCKS(m2_blocks)},
    {.title = PORTS_TITLE, .heading = "NANO SIM", BLOCKS(nano_sim_blocks)},
    {.title = PORTS_TITLE, .heading = "3.5 Audio", BLOCKS(audio_blocks)},
};

static_assert(COUNT_OF(ports_labels) == COUNT_OF(ports_pages), "A label per page");

const HelpSection help_ports = {
    .title = "Help > Ports",
    .labels = ports_labels,
    .pages = ports_pages,
    .count = COUNT_OF(ports_pages),
};

// Troubleshooting

#define TROUBLESHOOTING_TITLE "Flipper One - Help > Troubleshooting"

static const TextPageBlock cant_boot_blocks[] = {
    PARAGRAPH(
        "Check whether your SD card or UFS has Linux image\n"
        "on it. Or use Start Recovery\n"
        "in Settings - System - CPU Recovery."),
};

static const TextPageBlock doesnt_charge_blocks[] = {
    PARAGRAPH(
        "Flipper One can be charged only through USB-C1 port.\n"
        "Check battery in Settings - Power - Battery Info."),
};

static const TextPageBlock additional_help_blocks[] = {
    {.type = TextPageBlockImage, .image = &help_docs_qr, .text = "For docs and support\ngo to docs.flipper.net/one", .text_y = 20},
};

static const char* const troubleshooting_labels[] = {
    "Can't boot Linux mode",
    "Doesn't charge",
    "Additional help",
};

static const TextPageContent troubleshooting_pages[] = {
    {.title = TROUBLESHOOTING_TITLE, .heading = "Can't boot Linux mode", BLOCKS(cant_boot_blocks)},
    {.title = TROUBLESHOOTING_TITLE, .heading = "Doesn't charge", BLOCKS(doesnt_charge_blocks)},
    {.title = TROUBLESHOOTING_TITLE, .heading = "Need additional help?", BLOCKS(additional_help_blocks)},
};

static_assert(COUNT_OF(troubleshooting_labels) == COUNT_OF(troubleshooting_pages), "A label per page");

const HelpSection help_troubleshooting = {
    .title = "Help > Troubleshooting",
    .labels = troubleshooting_labels,
    .pages = troubleshooting_pages,
    .count = COUNT_OF(troubleshooting_pages),
};
