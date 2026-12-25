# Flipper One Control (FlipCTL): the MCU, display and buttons of f2 on a board of their own.
# No battery, charger, PD, USB-C mux, haptic, touchpad, headphones, LED chains or main
# expander; the host is a computer on USB, or a board on the 40-pin header.
fw_base(f2)

# Replaced by targets/f160/src/absent_services.c
fw_remove(
    applications/services/haptic/haptic.c
    applications/services/headphones/headphones.c
    applications/services/input_touch/input_touch.c
)
