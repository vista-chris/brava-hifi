"""Two checks for the fixes, both transcribed line-by-line from the sketch.

1. boot timing  - simulate the updateScrollText() / updateSoundModeAnimation() tick
                  loops to get the real worst-case boot duration for BOOT_MAX_MS.
2. volume slots - replay the BT/AUX/UPDATE transitions through the old and the new
                  switch logic to show which slot (if any) gets clobbered.
"""

# ---------------------------------------------------------------- boot timing --

SCROLL_START_OFFSET = -4          # line 69
SCROLL_DELAY_FAST = 200           # line 92
SCROLL_DELAY_BOOT = 250           # line 93
SOUND_MODE_FRAME_MS = 130         # line 97
SOUND_MODE_HOLD_MS = 1200         # line 98
HELLO_LEN = 5                     # HELLO[] = H,E,L,L,O
BOOT_LABEL_LEN = 4                # BOOT_AUX[] / BOOT_BT[]
# sound-mode segment counts: HIFI 4, DTS 3, MUSIC 5, VOCAL 5, SURROUND 8, PARTY 5, MOVIE 5
SOUND_MODE_LENGTHS = {
    "HIFI": 4, "DTS": 3, "MUSIC": 5, "VOCAL": 5,
    "SURROUND": 8, "PARTY": 5, "MOVIE": 5,
}


def boot_duration(sound_len, loop_overhead_ms=0):
    """Run the animation state machines until the chain reaches finishBoot()."""
    t = 0
    scrolling, scroll_len, scroll_delay, scroll_step, last_scroll = True, HELLO_LEN, SCROLL_DELAY_FAST, SCROLL_START_OFFSET, 0
    sound_active, sound_step, sound_holding, last_sound, hold_start = False, 0, False, 0, 0
    boot_phase, log = "HELLO", {}

    while t <= 60000:
        t += 1 + loop_overhead_ms          # one loop() pass: delay(1) + work

        if scrolling and t - last_scroll >= scroll_delay:          # updateScrollText()
            last_scroll = t
            scroll_step += 1
            if scroll_step > scroll_len:
                scrolling = False
                if boot_phase == "HELLO":
                    boot_phase, log["hello_done"] = "INPUT", t
                    scrolling, scroll_len, scroll_delay, scroll_step, last_scroll = (
                        True, BOOT_LABEL_LEN, SCROLL_DELAY_BOOT, SCROLL_START_OFFSET, t)
                elif boot_phase == "INPUT":
                    boot_phase, log["label_done"] = "SOUND_MODE", t
                    log["label_frames"] = BOOT_LABEL_LEN + 5
                    sound_active, sound_step, sound_holding, last_sound = True, SCROLL_START_OFFSET, False, t

        if sound_active and t - last_sound >= SOUND_MODE_FRAME_MS:  # updateSoundModeAnimation()
            last_sound = t
            settle = 0 if sound_len <= 4 else sound_len - 4
            if sound_step <= settle:
                sound_step += 1
            elif not sound_holding:
                sound_holding, hold_start = True, t
            elif t - hold_start >= SOUND_MODE_HOLD_MS:
                log["finish_boot"] = t
                log["sound_hold_start"] = hold_start
                return log
    raise RuntimeError("never finished")


print("=== 1. boot animation timing (ideal loop, then with 2 ms/iteration overhead) ===")
print(f"{'mode':<10}{'segs':>5}{'frames':>8}{'HELLO':>8}{'label':>8}{'sound':>8}{'total':>8}"
      f"{'  |  +2ms/iter':>15}")
worst = 0
for name, ln in SOUND_MODE_LENGTHS.items():
    a = boot_duration(ln, 0)
    b = boot_duration(ln, 2)
    worst = max(worst, b["finish_boot"])
    print(f"{name:<10}{ln:>5}{ln + 5:>8}{a['hello_done']:>8}{a['label_done']:>8}"
          f"{a['sound_hold_start'] - a['label_done']:>8}{a['finish_boot']:>8}"
          f"{b['finish_boot']:>15}")
print(f"\nworst case (SURROUND, +2 ms/iteration) = {worst} ms")
print(f"BOOT_MAX_MS                            = 9000 ms   -> margin {9000 - worst} ms")
print(f"old BOOT_MAX_MS                        = 5000 ms   -> short by {worst - 5000} ms")

# --------------------------------------------------------------- volume slots --

BT, AUX, UPDATE = 0, 1, 2
NAMES = {BT: "BT", AUX: "AUX", UPDATE: "UPDATE"}


def transition(state, event):
    """Apply one transition through either the old or the new switch logic."""
    src, ch, mode, pre, fixed = state
    if event == "enter_update":
        pre = mode
        mode = UPDATE
    elif event == "exit_update":
        if pre == AUX:
            if fixed:
                mode = AUX                      # restoreSourceAudioPath(): no swap
            else:
                src[BT] = ch[0]                 # old switchToAUXMode()
                ch[0] = src[AUX]
                mode = AUX
        else:
            if fixed:
                mode = BT                       # restoreSourceAudioPath(): no swap
            else:
                src[AUX] = ch[0]                # old switchToBluetoothMode()
                ch[0] = src[BT]
                mode = BT
    elif event == "key_to_aux":                 # IR MODE_SWITCH while on BT
        if fixed and mode != BT:                # new guard: swap only from BT
            pass
        else:
            src[BT] = ch[0]
            ch[0] = src[AUX]
        mode = AUX
    elif event == "key_to_bt":                  # IR MODE_SWITCH while on AUX
        if fixed and mode != AUX:               # new guard: swap only from AUX
            pass
        else:
            src[AUX] = ch[0]
            ch[0] = src[BT]
        mode = BT
    return (src, ch, mode, pre, fixed)


def run(events, start_mode, bt_vol, aux_vol, fixed):
    state = ([bt_vol, aux_vol], [bt_vol if start_mode == BT else aux_vol], start_mode, BT, fixed)
    rows = [("start (" + NAMES[start_mode] + ")", state[0][:], state[1][0])]
    for ev in events:
        state = transition(state, ev)
        rows.append((ev, state[0][:], state[1][0]))
    return rows


scenarios = [
    ("BT session -> UPDATE -> exit", BT, ["enter_update", "exit_update"]),
    ("AUX session -> UPDATE -> exit", AUX, ["enter_update", "exit_update"]),
    ("real switch BT -> AUX -> BT", BT, ["key_to_aux", "key_to_bt"]),
]

print("\n=== 2. volume slots: BT=50, AUX=20 (sourceVolume[BT], sourceVolume[AUX]) ===")
for title, start, events in scenarios:
    print(f"\n{title}")
    print(f"  {'step':<28}{'OLD saved [BT,AUX]':>22}{'NEW saved [BT,AUX]':>22}")
    old = run(events, start, 50, 20, fixed=False)
    new = run(events, start, 50, 20, fixed=True)
    for (step, o, _), (_, n, _) in zip(old, new):
        flag = "   <-- CORRUPTED" if o != [50, 20] else ""
        print(f"  {step:<28}{str(o):>22}{str(n):>22}{flag}")
