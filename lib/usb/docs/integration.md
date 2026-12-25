# Integration: the runtime around the core

How the PD stack is run on the device: the thread and event loop that drive the core, the register file image the host reads, and the hooks through which the product supplies power and policy. The core is `lib/usb` (`UcsiPpm`, a state machine with no threads, timers or bus of its own); the runtime is `lib/usb_v2` (`UsbPd`, in `src/usb_pd.c`); the product side is the `pd` service in `applications/services/pd` and the intercom glue in `applications/services/i2c_negotiator`. What the core does with the chip and the partner is in [protocol.md](protocol.md), [type-c.md](type-c.md), [policy-engine.md](policy-engine.md) and [ucsi-commands.md](ucsi-commands.md).

This document describes the intended behaviour. Where the code is known to differ, the difference is listed in [known-issues.md](known-issues.md), not here.

Terms:

- **The core**: `UcsiPpm`, driven entirely through calls from one thread; it reaches hardware only through the callbacks in `UcsiPpmConfig`.
- **The runtime**: `UsbPd`, the worker thread that owns the core, the I2C traffic, the chip's interrupt line INT_N, every timer, and the image (§5).
- **The service**: the `pd` service, which configures the runtime with the device's policy and power path and holds the `UsbPd` handle for the rest of the firmware. **The power service** is a different one: the firmware's charger driver, which the service calls for VBUS and the supply.
- **The intercom**: the I2C register space the host CPU reads and writes, `docs/protocols/HostI2C.md`; the UCSI register file is one window of it.
- **OPM, PPM**: the host's `ucsi` driver, and this stack as the policy manager it talks to (ucsi-commands.md).
- **The tick**: one pass of the core, `ucsi_ppm_tick` (§2). **A send point** is where the core puts a queued PD frame on the wire (protocol.md §5).

## 1. Who owns what

| | Core | Runtime | Service, intercom |
|---|---|---|---|
| Type-C, PD, UCSI commands | yes | | |
| thread, event loop, deadlines | | yes | |
| I2C to the chip, INT_N | | yes, on the bus the service names | |
| UCSI register file | the file itself | the image the host reads (§5) | the intercom window and interrupt |
| VBUS, supply, charger input | | | yes, through the power service |
| PDO lists, CC mode, identity, capability flags | | defaults | the device's values |

## 2. The core's contract

The core is single-threaded: every entry point is called from the worker, and every callback runs inside that call, on the worker, so a callback may not call back into the core. Two entry points are the exception, safe from any context, interrupts included: the chip-interrupt and power-ready notifications only set a flag the next tick consumes. On the device both are called from the worker itself.

The entry points are init, deinit and reset; the tick; the next deadline (`ucsi_ppm_next_timeout_ms`: milliseconds until a Type-C, policy engine or protocol layer timer is due, zero when work is already pending, "none" when nothing is armed); the two notifications; the register file read and write; and the connector state and contract getters the runtime snapshots for other threads. Init refuses a config without the required callbacks, a `supports_*` flag for a feature the PPM has no code for (alternate modes, external supply notification, GET_PD_MESSAGE, GET_ATTENTION_VDO, firmware update, SECURITY_REQUEST, SET_RETIMER_MODE, chunking), a chip address outside 0x22 to 0x25, an identity with VID or PID zero, a PDO list that is empty, does not start with Fixed 5 V, holds a PDO that is not a Fixed supply or has no current (what SET_PDOS refuses too), a sink PDO under `sink_min_current_ma` or that minimum off the 10 mA grid a Request carries, or has Fixed voltages out of ascending order or repeated, a source list whose voltages the comparator cannot tell apart (type-c.md §9), a `source_current_step_ma` off the PDO's 10 mA grid or a Fixed source current that is not a multiple of it, the Disabled CC mode without the capability flag for it, or no power source flag.

**A host command** runs inside the register file write, before the tick (ucsi-commands.md §2); a PD message it queued leaves at the send point right after it.

**One tick**, in order: the chip's interrupt registers are pumped while INT_N stays low, at most 8 times, with a send point after each pump (protocol.md §3); the power-ready flag is consumed, which sends PS_RDY (policy-engine.md §3); Type-C and then the policy engine run their timers; the sink current limit and our Rp are brought in line with what the state machines just decided, so a contract that came up this tick is reported instead of the Rp advertisement it replaces; a last send point puts out whatever the tick queued.

## 3. The worker

The runtime starts one thread, `UsbPd`, at high priority with a 2 KB stack: PD runs on millisecond deadlines, and at normal priority the worker would wait out the slices of whatever services are busy. The thread runs a `FuriEventLoop`; `usb_pd_alloc` makes the instance, so that the service can keep it and subscribe before anything runs, and `usb_pd_start` starts the worker, blocks until it has brought the chip up and returns false if that failed, in which case the service frees the instance and runs on without a PD stack. The runtime requires the VBUS and supply hooks, and either INT_N or a poll period.

The worker sleeps until one of these custom events: INT_N fell (the ISR posts the event and stamps the time); the host rang the doorbell (§5); a local reset was asked for; the core asked for an immediate tick; stop. Within one batch they are handled in the order interrupt, reset, doorbell, and then one tick runs; stop ends the loop instead. Two timers also run a tick: the deadline timer, one-shot, re-armed after every tick to what the core reported and stopped when the core has nothing armed; and the poll timer, periodic at 250 ms by default, which pumps the chip's interrupt registers as if INT_N had fired, so a lost edge costs at most one period, and is the only event source when no INT_N pin is given. A quiet chip yields no events from a poll. With nothing attached and no deadline armed the thread sleeps between polls.

**After every tick**, the epilogue: the PPM-owned fields of the image are refreshed from the core under the image lock (§5); an alert the core raised during the tick is delivered now, after the refresh, so the host finds CCI coherent the moment the line drops; the connector state and contract are snapshotted for the thread-safe getters, and a change in either is published on the runtime's pubsub, on the worker thread; then the deadline timer is re-armed. A deadline of zero is posted as an immediate-tick event, since a zero timer would fire only after the next loop iteration. Then the lines the tick logged are written out (§4). An interrupt served more than 1 ms after its edge and a tick longer than 8 ms are logged.

**Teardown** (`usb_pd_free`): the stop event ends the loop; the worker removes the interrupt, frees the timers, deinitialises the core, which leaves the chip inert with open terminations, and exits; the caller joins it. The service runs for the life of the firmware and never calls it.

## 4. Logging

The core logs through a callback, and the runtime holds those lines in a ring of 32 entries of 160 characters until the tick is over: a log line costs the better part of a millisecond in the sinks, and the software GoodCRC the core sends (protocol.md §4) has 1.1 ms in total. Lines above the firmware's log level are dropped at once; a full ring drops the rest and reports the count afterwards. The flush after the tick stops as soon as INT_N is low again, the chip comes first and the remaining lines wait for the next tick. The runtime's own lines (bus failures, a rejected host write) go into the same ring, and the service's lines from the hooks and the pubsub (§6) reach it through `usb_pd_log`, which puts a line from the worker thread in the ring and one from any other thread straight into the log.

## 5. The UCSI register file image

The host sees the 528-byte UCSI register file as a byte-addressed window of the intercom (`docs/protocols/HostI2C.md`, UCSI section), served straight from an image the runtime keeps in RAM for the life of the instance: the slave ISR copies from it and nothing else. The image is split by field ownership, and the two sets never overlap: VERSION, CCI and MESSAGE_IN are refreshed from the core by the epilogue; CONTROL (offsets 8 to 15) and MESSAGE_OUT are written by the host and read back exactly what it wrote. A write that is not entirely inside one of those two fields is refused: the write call returns false and the intercom counts it as an invalid write.

**The image lock** is the product's: on the device the reader is the I2C slave ISR, which the firmware's critical section does not mask, so the pd service supplies the intercom's register lock, taken by the epilogue while it refreshes and by the write path while it stores host bytes; the write path runs in the intercom's ring software interrupt, so the lock has to work from interrupt context. Without one the runtime uses the firmware's critical section, enough only where no reader runs above it. The lock keeps every refresh whole against the ISR. That one host read sees one image, byte after byte, is the intercom's doing: at the first byte of a read transaction it copies the window from that byte to its end and serves the rest of the transaction from the copy, taken afresh on a START or an address write, so a CCI read that crosses a refresh is the old value or the new one, never bytes of both. Two transactions, CCI and then MESSAGE_IN, may see two images; MESSAGE_IN of a completed command does not change before the OPM acknowledges it, so that costs nothing.

**The doorbell**: host writes land in the image from any context, in any chunks, bytes included. Only a write that covers the last byte of CONTROL (offset 15) wakes the worker, so an opcode byte written first never dispatches half a command. The worker copies MESSAGE_OUT and CONTROL out of the image under the image lock and pushes them into the core in that order, parameters before the command; the core dispatches on a non-zero opcode byte. From that write's arrival in the image until the worker has taken the command, CCI there holds the connector change alone: the completion of the command before is not an answer to this one. The intercom brings the write in from its software interrupt, some 150 us after the bus, and a read before that still finds the old CCI. The alert the command raises reaches the host as the UCSI interrupt of the intercom, raised by the service's alert callback after the epilogue refreshed CCI.

**Reset**: `usb_pd_reset` posts a reset event, and the worker runs the core's reset between ticks, the out-of-band equivalent of PPM_RESET that cannot collide with a host command in flight. It takes back a doorbell the worker has not served yet and marks the reset pending, both under the image lock, so a command of the host being reset never runs after the reset; one written after the call waits for the reset even if the worker looks at the doorbell before it serves the reset, and runs right after it. Resets made before the worker serves one are served together, so a later reset event finds none pending and leaves the result of a command run after them alone (ucsi-commands.md §2 has the reset table). The host service uses it when it cycles the host's power, so the Linux driver boots into a clean PPM; no alert is raised for it, since the host is not running. The core zeroes its own register file and the image keeps the host's last CONTROL and MESSAGE_OUT bytes; the host owns those fields and rewrites them before every command.

When the stack failed to come up, the intercom maps no UCSI window and the host reads VERSION as zero, which is how the `ucsi` driver learns there is no PPM.

## 6. Product hooks

The core's hooks run on the worker thread, inside a tick or a host command; the image lock also runs from the intercom's interrupt, and the VBUS hook also from reset and teardown. A hook that blocks on the power service, or on the I2C bus the chip shares, stalls PD for that long, so a hook may block only where no frame can be on the wire: at attach and detach, and after our Accept, when the partner waits for PS_RDY. The others answer from cached values or hand the work to the service's own thread.

| Hook | When the core calls it | On the device |
|---|---|---|
| `vbus_source_set` | on when we commit as a source, off at detach (type-c.md §2, §4); in a PR_Swap, off when we stop sourcing and on when we start (policy-engine.md §5); off and on again around a Hard Reset as source (policy-engine.md §7). A false return to "on" means the supply is off and the port goes through Error Recovery; a false return to "off" at a teardown holds the port in Error Recovery, asked again, until it returns true. A "true" is checked: VBUS must be up within tSrcTurnOn and stay up while on (type-c.md §9) | the charger's OTG boost through the power service, synchronous |
| `vbus_source_prepare`, optional | just before `vbus_source_set(true)`, ahead of the port's last look at VBUS and CC (type-c.md §9): whatever takes time belongs here, so that the switch follows the look at once. The switch-on may still be called off after it. A false return fails the switch-on, as a false from `vbus_source_set(true)` | the converter's 5 V and 3 A; `vbus_source_set(true)` then arms the charger's watchdog and sets EN_OTG |
| `vbus_discharge_set`, optional | on while VBUS drains to vSafe0V, in a source-to-sink PR_Swap (off after) or a Hard Reset as source (on through tSrcRecover, off just before `vbus_source_set(true)`), and in a source attach over VBUS still up. Returns whether the switch took: a refused one is asked again, every 10 ms and after ten refusals once a second, and `vbus_source_set(true)` is not called until an off took | the charger's VBUS pull-down, synchronous |
| `i2c_write_by`, optional | a FIFO write that must not start late, a source's PS_RDY: the write as `i2c_write` does it, but with the bus taken and the time at or past the deadline given, nothing is written and the answer is Busy (policy-engine.md §3). Without it the wait for a shared bus is covered by a 20 ms reserve only | after taking the bus, compared with the tick |
| `vbus_read_mv`, optional | VBUS in mV as the product measures it; read before our supply goes on and while VBUS drains, so vSafe0V is the spec's 0.8 V and not the comparator's 0.42 V step (protocol.md §2). False: not read, taken as VBUS not at vSafe0V | the charger's VBUS ADC, synchronous |
| `vbus_read_age_ms` | how old a `vbus_read_mv` answer may be: a reading counts once VBUS has been under vSafe0V on the comparator that long, and a PR_Swap's limit to switch on grows by it, up to 225 ms after the partner's PS_RDY | 50: the BQ25798's 11 channels at 3 ms each (12-bit), a round of 33-36 ms on the bench |
| `power_supply_set` | tSrcTransition after the Accept of a Request as a source is acknowledged, with the PDO's voltage and current (policy-engine.md §3). A false return is a Hard Reset at once, since the Accept is already out. PS_RDY goes `source_supply_settle_ms` after the call returns, counted by the core from this transition's call so that nothing from an earlier one can stand for it, and once VBUS, read through the chip's comparator, is at the new voltage (protocol.md §2); the comparator's window is wider than the PDO's tolerance, so it does not show on its own that the rail has settled | the charger's OTG parameters; 50 ms to settle, since the write returning says only that the charger took it (a time not yet measured on the bench) |
| `has_alt_power` | while we sink, before anything that takes the partner's VBUS away: becoming the source through a swap, whether the partner or the OPM asks for it, CONNECTOR_RESET, switching the sink path off. Whether losing VBUS leaves the device powered | a flag refreshed every 10 s on the service thread from the fuel gauge: gauge present, charge at least 5 % and not flagged fully discharged. Any read failure counts as no battery |
| `sink_limits_set` | at the end of a tick in which what we may draw as a sink changed (type-c.md §3): the current, the VBUS voltage it is for, the tag (None, Type-C, Type-C only or PD contract) and a sequence number, to be handed back through `usb_pd_notify_sink_limits_applied` once the set is in force | queued to the service thread, which applies the latest set to the charger, never dropped, and acknowledges it when every write landed. The current goes to the input limit, with a 100 mA floor when nothing is granted, from the first tick after boot, enough for the MCU alone, which draws tens of milliamps; the charger's input current optimisation is enabled only for Type-C only, since it draws until the source sags, which Hard Resets a PD partner mid-negotiation; there a USB default source's 500 mA becomes 3 A for it to work under (type-c.md §3), written only once ICO is on and the voltage limit in: while the charger refuses either, the limit stays at 500 mA and all is tried again. The voltage sets the input voltage threshold: 85 % of it, 4.4 V floor, the floor too when the voltage is 0; written when it moves and when the tag changes, as the charger sets the threshold itself at a plug-in |
| `pdos_accept`, optional | a well-formed SET_PDOS list before it is installed, and the source list a SET_POWER_LEVEL cap leaves | 5 V floor; 9 V, 20 W and at least 120 mA as a source, 20 V and 25 W as a sink; 3 A; refusal is PPM Policy Conflict |
| `sink_path_set`, optional | SET_SINK_PATH, and back on at detach | not given: the power service has no input-disable yet, so the command is Not Supported |
| `log_enabled`, optional | before a bus read made only for a log line; without it every line is taken as printed | the firmware's log level |
| `ucsi_alert` | CCI has news, after the image refresh | raises the intercom's UCSI interrupt |
| `ucsi_lock`, `ucsi_unlock`, both or neither | around every image update | the intercom's register lock |

The pubsub delivers connector state and contract changes on the worker thread; the service logs them. The input voltage threshold comes with the sink limits, not from these events: the charger derives it from the VBUS present when the adapter appeared, always 5 V, and never revisits it, so the service sets it from the voltage of each set. The floor while VBUS moves keeps a threshold from a higher voltage from cutting the input for the length of a move down.

A limit the charger did not take (the current, the threshold or the optimisation switch) stays owed: the service writes it again from a timer, 100 ms later and then at doubling intervals up to 5 s, with whatever the latest value is by then, until it lands. A set replaced while it is being written, a detach's for one, is given up at its next step and not reported as applied: the limit is never raised for a source that has gone.

## 7. The device's policy

The policy values are set in the service even where they match the runtime's default, so that a default changing in `lib/usb_v2` cannot change the port; the runtime's plumbing (poll period, stack, bus, chip address) is left to the defaults. DRP with Rp 3 A: 15 W at 5 V is guaranteed to any sink, Rp is what a Type-C-only partner may draw; the OTG boost starts at 5 V and that current until a Request retunes it. The PDO lists are the VIF's without its PPS entries: source 5 V 3 A and 9 V 2.2 A (the Power Rules' 2.22 A cut to the charger's 40 mA OTG step), 20 W, with Unconstrained Power false because the device runs off one cell; sink 5 V 3 A, 9 V 2.22 A, 12 V 1.8 A, 15 V 1.66 A and 20 V 1.25 A, 25 W at most, 12 V preferred (policy-engine.md §2). The identity's VID and PID are those of the USB device, the hardware version from the OTP, firmware version 1, no XID. Capabilities: USB PD, Type-C Current, VBUS-powered, USB 2 and USB 3 capable, and the optional UCSI features the library implements (SET_CCOM, PDO Details, Cable Details, PD Reset and Negotiated Power Level notifications), so the Linux driver reads the port's and the partner's PDOs and the cable (ucsi-commands.md §6, §7). INT_N is taken on its direct GPIO rather than through the expander: no I2C round trip to learn who interrupted. The `drp_advertise_first` field is accepted and ignored: the chip's toggle decides which role is tried first. No second user of the FUSB302 may run beside the runtime.

## 8. Timers and sizes

| What | Value |
|---|---|
| worker priority, stack | high, 2 KB |
| poll timer | 250 ms, 0 disables |
| pumps per tick | 8 |
| pump period of a chip not read to the end | 1 ms for 50 ms, then Error Recovery; 100 ms if that does not help |
| late-interrupt warning | 1 ms |
| long-tick warning | 8 ms |
| log ring | 32 lines of 160 characters |
| alternate-power refresh | 10 s, 5 % charge floor |
| sink input floor | 100 mA |
| input voltage threshold | 85 % of the contract, 4.4 V floor |
| UCSI image | 528 bytes; CONTROL 8 to 15, doorbell at 15 |
