# Protocol layer and the FUSB302

How `lib/usb` gets a PD message onto the CC wire and off it: what the FUSB302 does by itself, what the protocol layer adds, and how the chip is driven. The code is `src/ucsi_ppm_prl.c` (the protocol layer) and `src/ucsi_ppm_phy.c` (the chip driver). The policy engine ([policy-engine.md](policy-engine.md)) and Type-C ([type-c.md](type-c.md)) say *when* the calls below are made; this document says what they do.

This document describes the intended behaviour. Where the code is known to differ, the difference is listed in [known-issues.md](known-issues.md), not here.

Terms:

- **Frame**: one PD message on the wire: SOP, header, data objects, CRC. The chip codes the bits; the software sees the header and objects.
- **GoodCRC**: the acknowledgement every frame draws from its receiver, due within tReceive (1.1 ms) of the frame's end. **Auto-GoodCRC** is the chip sending it by itself, with a header from a register the software keeps in step with the roles.
- **Verdict**: the chip's report on a frame it was given: acknowledged, retries exhausted, or aborted by a collision. **Transmit failure** is what the policy engine hears when a frame did not get through, whichever of three ways (§5, §6); it cannot tell them apart.
- **The pump**: one read of the chip's interrupt and status registers, turned into events for the layers above. **The tick** is the service pass that runs it and the state machines (policy-engine.md). Every event goes to Type-C first, then the protocol layer, then the policy engine.
- **INT_N**: the chip's interrupt pin, held low until every interrupt register has been read. "A CC pin" is always written out.
- **AMS, SenderResponse**: as in policy-engine.md: an exchange one side starts, and the timer the starter runs for the answer.
- **FIFO flush**: a register write that empties one of the chip's two FIFOs. **Send point**: where the software puts a queued frame on the wire (§5).

## 1. Division of labour

| The chip does | The software does |
|---|---|
| partner detection by toggling Rp and Rd | reads the result and writes the termination for the role (type-c.md §2) |
| BMC coding, CRC generation and checking | builds and parses headers and objects |
| GoodCRC for every received frame but one | GoodCRC for that one message type (§4) |
| retransmission of an unacknowledged frame, nRetryCount times | MessageID stamping, duplicate detection, the retry after a collision |
| Hard Reset signalling, sent and detected | everything a reset means (§7) |
| VBUS presence, the CC and VBUS comparator | the thresholds and the order of measurements, in one owner (`ucsi_ppm_cmp.c`), and the VBUS polling of a PR_Swap |

nRetryCount is 2 (three attempts) for an R3.0 partner and 3 once the partner is known to be R2.0 (§7), the spec's values for each revision. The chip's own Soft_Reset and Hard Reset automation stays off: the policy engine decides when a reset is due.

## 2. Configuring the chip

**Initialisation**, also how a session is torn down and how an attached port is rebuilt after a Hard Reset (type-c.md §4, §6): a software reset, every power block on, the interrupt masks, the global interrupt enable. After it the chip is silent: no toggle, no PD, and only the Rd on both CC pins that the reset leaves. Open interrupts: CC level, collision, a frame with a good CRC received (I_CRC_CHK), comparator, VBUS, Hard Reset received and sent, transmit success and failure, toggle done, and the chip's own GoodCRC sent (I_GCRCSENT). Masked: wake, alert, CC activity, Soft_Reset received (the frame in the FIFO says it), the failure of the chip's Soft_Reset automation, and VCONN over-current and over-temperature.

**Toggle**: the mode (source, sink or DRP), stop on Rd only (type-c.md §2), a 40 ms power-saving gap between cycles. The chip starts detection on the rising edge of the enable bit, so the register is written to zero first; re-arming after the toggle has stopped on a partner would otherwise never restart it. The result, the role and the CC pin, is in a register of its own, read when the toggle-done interrupt comes; if that read fails, it is read again at the next tick.

**Terminations**: as a source, Rp on the active CC pin and the comparator routed to it, in one write, because the chip does not keep Rp asserted after its toggle stops. As a sink, Rd on both CC pins and the comparator on the active one. The transmit driver is routed to the active CC pin with them. Open terminations are an explicit write of zero, the reset value being Rd on both pins.

**Rp and the detach threshold** are one setting, written by the comparator manager (below): HOST_CUR, then the threshold for it, at once or, while a measurement holds the comparator, as that measurement ends. The CC voltage a partner's Rd produces scales with our pull-up current, and the chip's reset threshold reads a live partner at Rp 3 A as gone. The threshold has to clear the highest voltage a legal Rd may present and stay under the lowest at which the partner may be declared gone (Type-C R2.5 Table 4-37, for a current-source pull-up). The comparator steps in 42 mV:

| Rp | Rd present, max | Disconnect, min | Threshold |
|---|---|---|---|
| 3 A | 2.181 V | 2.432 V | 2.310 V |
| 1.5 A | 1.320 V | 1.441 V | 1.386 V |
| default | 1.320 V | 1.321 V | 1.344 V, the first step above 1.320 V: the window is narrower than a step |

**PD enable**, at attach: the PD block is reset and both FIFOs flushed, so frames the partner sent before we could acknowledge them are not the first thing read; auto-GoodCRC and auto-retry go on; the toggle is stopped last. The chip does not receive PD while the toggle runs, and a flush during a reception leaves the frame in the FIFO without its start token, read back as garbage though the chip acknowledged it; a partner that advertises the moment VBUS is up puts its first frame exactly there. The revision field of the auto-GoodCRC header is pinned to R2.0: the chip's encoding stops there, the reserved codes make it stop acknowledging whole message types, and a GoodCRC's revision takes no part in revision negotiation (§7). The role bits of that header are written at attach and after every role change (type-c.md §2, policy-engine.md §5).

**Measurements**: VBUS presence is the chip's VBUS-OK level, as an event or polled. Its threshold (FUSB302: 4.0 V, 4.5 V in another place of the datasheet) is under vSafe5V's 4.75 V, so VBUS-OK taken as our 5 V being up passes a supply stuck in between; accepted, as our supply is a regulated one that only sags there when overloaded. VBUS voltage is the comparator against a threshold, the input divided by ten so the step is 420 mV. A threshold is rounded so that the answer never claims more than was asked: "above X" at the step at or over X, "below X" at the step at or under it, so vSafe0V (0.8 V) is read as below 0.42 V. A product that reads VBUS itself (`vbus_read_mv`, the charger's ADC) gets vSafe0V by the spec's 0.8 V instead: the comparator at the step over it, 0.84 V, and the reading at or under 0.8 V, both needed; a reading that fails is VBUS not at vSafe0V. Without it a sink whose leakage holds an open VBUS at 0.6 V never gets our supply. The reading lags by up to its age (`vbus_read_age_ms`, the ADC's round over its channels), so it counts only once the comparator has had VBUS under its step that long, counted from the last measurement that had it above: the reading is then of the bus since, and the comparator is read again with it. The switch-on waits for that without measuring; a drain keeps polling. Our supply going off starts a new power cycle: a switch-on under way and a drain's measurement are dropped, and the next ones count the age afresh. PS_RDY's window for a voltage is its 5% tolerance widened by one step each way, both edges rounded inward. The policy engine polls the comparator for vSafe0V during a PR_Swap and, as a source, for the new voltage before PS_RDY; the Power Path for vSafe0V before our supply goes on and for VBUS up at tSrcTurnOn.

**The comparator settles.** COMP follows a write that moves it, MEASURE or the Rp current, only some time later; read earlier, it answers for the setting before. On the f2 bench a read about 50 us after a MEASURE write was stale and the next, about 100 us later, was not; Chromium EC waits 350 us before it reads VBUS, Linux 50 to 100 us. A blocking wait that long would hold the worker past the time a GoodCRC is owed, so the comparator has one owner, the comparator manager (`ucsi_ppm_cmp.c`), which knows what it is set to, spreads every measurement over ticks and is the only one to write MEASURE and HOST_CUR. A measurement writes its threshold and reads COMP on a tick at least 2 ms of the millisecond clock after the write is done (one real millisecond at least; the time the bus took to write does not count), then the second threshold of a window the same way; two reads more than 6 ms apart, a late worker in between, are no one voltage: the measurement fails and the requester asks again. Then the CC detach threshold goes back, and CC is read once it has settled before the next measurement starts. A write that fails, of Rp or of the threshold, leaves the setting unknown, and COMP then says nothing about CC; the manager alone writes it again, a settle later. Until a write has settled the comparator says nothing about CC either: a COMP edge in the meantime is not taken as a detach, and a read at the settle's end, as a source, catches a partner that left meanwhile. That read is owed until it succeeds: a failed one is tried again a settle later. After 5 failures in a row, of writes or reads, counted at the failure, a source goes to Error Recovery, our supply off, the partner unknown. The same holds after every Rp change. A measurement's outcome goes to its requester only, for the thresholds it asked, in the worker pass it came in and in no later one: by the next pass the bus may have moved without an edge to tell. A new supply setting drops a window measured for the one before. One requester holds the comparator at a time, others wait until it is free, and a measurement starts no sooner than 8 ms after the last ended, so a caller polling every pass does not keep the shared bus busy. The callers poll: a give-up timer is taken on an answer, and while a measurement is still under way at most 20 ms past the deadline, counted from the request's first wait. A measurement may also read CC on the settled watch, BC_LVL and COMP, in the same call that writes its VBUS threshold: our supply's switch-on uses it (type-c.md §2). The Rp a source presents is the two-bit CC level, meaningful only while the line is idle: the CC level event carries the chip's activity flag for that, a polled reading does not and is taken only where the line is known idle (type-c.md §2, §4).

## 3. The pump

INT_N is a level, so the tick pumps while it stays low, up to 8 times a pass, with a send point (§5) between pumps so a partner that keeps talking cannot hold our answer past its SenderResponse. A send point that finds INT_N low flags it, so the next tick comes at once. A pump whose read failed is the tick's last: on a hung bus each one waits for the bus's timeout, up to a second.

**Unread and lost.** The chip counts as unread from a tick that did not get to the end of what it holds, a read failed or INT_N still low after all 8 pumps, until one that did. Meanwhile it may hold a message, a collision or a verdict, so the protocol layer and the policy engine stand still: nothing is sent, nothing is presumed delivered, no deadline of theirs runs out, the supply and the roles stay. Only Type-C and the Power Path go on. The chip is pumped again every millisecond. Read to the end it has lost nothing, however late the worker came to it; still unread after 50 ms, it cannot be read. What it held is as old as the first word of it, though: the core keeps when that was, the INT_N edge or the first pump, and the deadlines of a PR_Swap that let our supply go on, tPSSourceOff and the time after the PS_RDY, start there (policy-engine.md §5). That is the earliest a message can have come, the edge may be of another interrupt: it only shortens a deadline, and never proves a message was in time. The reads of the interrupt block and of the receive FIFO empty what they read, so one that failed after it had begun has lost something, and nobody knows what: a new Source_Capabilities, a Hard Reset, our verdict. Only a failure the product reports as before the read began (`UcsiPpmStatusBusy`) lost nothing. Lost or unreadable, there is one way out: a port with a session goes through Error Recovery (type-c.md §5), one without starts its detection over, and either resets the chip. A chip that does not take the reset is pumped every 100 ms. This is for a fault of the hardware: the MCU is the only master of the bus.

One pump is one burst read of INTERRUPTA, INTERRUPTB, STATUS0, STATUS1 and INTERRUPT, which clears the interrupt bits. The events go out in a fixed order: CC level, comparator, VBUS, then Hard Reset received, Hard Reset sent, transmit success, transmit failure, collision, toggle done, then the received frames. Events with a follow-up value (the CC level and its activity flag, the comparator, VBUS) carry it from STATUS0 of the same burst; the toggle result is a separate read (§2). A verdict and a collision in one burst belong to different frames, since one frame is in flight at a time, so the verdict is taken first and the collision is then a GoodCRC's (§6). A burst with a Hard Reset, received or sent, delivers neither a verdict nor a collision: they are from before the reset (§7).

A burst the bus corrupted can come back as all ones, every event at once: the I2C master, a PIO state machine, detects a NACK on the address byte only, and undriven data reads as ones. A block with reserved bits set, or a FIFO both empty and full, is a bus fault: logged, not acted on, and lost (above).

The receive FIFO is drained on I_CRC_CHK or I_GCRCSENT, and also whenever STATUS1 shows it not empty with no interrupt saying so: a frame that landed while auto-GoodCRC was off has no interrupt and would otherwise sit at the head of the FIFO in front of every later message. The receive trusts that STATUS1 reading only if nothing since the burst has emptied the FIFO.

## 4. Receiving

A frame in the FIFO is one SOP token, two header bytes, four bytes per data object, and the four CRC bytes the chip has already checked. A token that is not SOP, SOP' or SOP'' means the FIFO is out of step with us: with the frame length unknown there is no skipping forward, and what it holds is lost (§3), as after a read of the frame cut short. SOP' and SOP'' are never enabled in the chip; one that arrives anyway goes up undeduplicated and the policy engine drops it.

The drain reads frames until the FIFO is empty. For each, in order:

1. **The software GoodCRC**, from inside the receive the moment the header is in (below).
2. **A frame of ours in flight** is off the wire, the bus being half duplex. A GoodCRC, a Soft_Reset or the answer the policy engine waits for means it was delivered with the verdict lost: presumed sent, the policy engine is not told and its timer for the answer keeps running from the queueing. Anything else came in place of the GoodCRC, and the transmit FIFO is flushed: the first message of an AMS of ours is parked as after a collision (§6), and the partner's message is handled as from Ready (accepted: a partner that did get our Request, the verdict lost, and speaks out of turn may for a moment see the old contract's current); any other frame of ours is lost with the AMS it belonged to, a Protocol Error the policy engine answers with a reset (policy-engine.md §7), and the partner's message is dropped unanswered.
3. **A GoodCRC in the FIFO** is a stray the chip left there, dropped: its MessageID is the partner's and would poison duplicate detection.
4. **The partner's revision** is observed (§7), on duplicates too; as a source only from a Request.
5. **A Soft_Reset** resets the protocol layer's state before duplicate detection: the partner's counter has just restarted at zero (§7).
6. **Duplicate detection** for SOP: a MessageID equal to the last accepted one is a retransmission the chip has already acknowledged, logged and dropped. It runs before the frame is weighed against one of ours in flight (§6): a repeat of the Request we are answering is not the partner interrupting our Accept.
7. **Delivery** to the policy engine.

**The one message the chip does not acknowledge** is Get_Source_Cap_Extended: measured, and the datasheet documents no such filter. Without the acknowledgement the partner retries, reports a failure to its policy engine and Soft_Resets, in a loop. So the protocol layer acknowledges it itself, inside the receive, before the objects and CRC are read, since the partner's tReceive runs from the end of the frame. To make that fast, the GoodCRC for the partner's *next* MessageID is **staged**: written into the transmit FIFO without the start token at an idle send point, while attached, so that when the frame arrives with the expected ID one write of the start bit sends it; otherwise the whole GoodCRC is written. Its header carries our power role, the policy engine's data role, the frame's MessageID and revision R2.0, like the chip's own, and is staged again after a role change. Anything we send flushes the staged frame first and the next idle send point stages it again. A software GoodCRC draws no verdict, so its time on the wire, 2 ms, is waited out before the next frame.

## 5. Transmitting

A frame is one burst write into the transmit FIFO: SOP tokens, a length token, the header with its object count patched to match the objects, the objects, then the CRC, end-of-packet, transmitter-off and transmitter-on tokens. The FIFO is flushed before every write, so a staged GoodCRC or the remains of a collided frame cannot go out in front of the new one as one corrupt transmission.

**A verdict names its frame.** Each verdict handed to the policy engine, the chip's or a give-up of our own, comes with the header of the frame it is about, and the policy engine acts on it only in the state that waits for that message: a failure of something else that was still queued does not end the AMS in progress.

**The queue.** The policy engine does not write to the chip; it queues a frame, and the protocol layer puts it on the wire at a send point. The bus is half duplex and the policy engine builds its answers from inside the drain: transmitting there drives CC while frames are still being read out, which a long extended answer does not survive. Frames leave in the order they were queued, one at a time, each at the first send point after the previous one has its verdict. The send points are after each pump of the tick, at the end of every tick, right after a UCSI command queued a message, and after the first message of an AMS the policy engine starts. The last kind only writes: a frame given up on is told to the policy engine by the tick's own send points, never from inside a step of its own, and nothing goes out before that.

**A send point** sends nothing while INT_N is low: the chip has a frame, a verdict or a collision to report first, and a frame written before that is read goes out blind and has the collision pinned on it. Nothing is written while a frame of ours still awaits its verdict or a software GoodCRC is on the wire, since the one FIFO corrupts both. The verdict normally arrives as an interrupt; the protocol layer also reports how long each wait has left, so the tick comes back for it. A verdict overdue by 15 ms, twice what the chip's three attempts with tReceive each can take, is presumed lost and the FIFO free. The receive path presumes the same: a frame from the partner after that window is not one spoken over ours.

**A refused write.** The chip NACKs FIFO writes for tens of milliseconds after the termination flip of a PR_Swap. A refused frame stays queued and the write is tried again every 5 ms, for up to 250 ms, with the MessageID it was stamped with; past that it is given up and the policy engine hears a transmit failure, made by the protocol layer, since the chip never took the frame. Frames queued behind it wait their turn, and stay queued when it is given up. A Hard Reset of ours drops the queue, the parked retry and a pending give-up before the signalling. One frame is the policy engine's to let go at every write, first or repeated: a source's PS_RDY, which says VBUS is at the new voltage as it goes out. It is written only in a worker pass in which VBUS was read inside the window, so after a refusal the window is read again, and until then the protocol layer asks for no wake of its own (policy-engine.md §3). That frame is marked, and the policy engine gives the PHY a deadline for each try of it: the PHY does not begin the write at or past it and reports the chip busy, checked after the flush, which takes the shared bus too, and by the product's `i2c_write_by` with the bus taken for the write.

**MessageID**: stamped from our counter as the frame is handed to the chip, and the counter advances only then, so a refused write keeps its ID. The chip's own retries keep it in hardware. A GoodCRC carries the partner's ID and never touches the counter.

## 6. Collisions

The partner was already driving CC when the chip went to transmit, so it did not: the chip aborts and reports a collision instead of waiting for an idle bus as a PD 2.0 PHY would, and the wait-and-retry is ours. The partner's frame is in the receive FIFO and is drained right after the event.

- **With a frame of ours the last thing given to the chip**, past its verdict window or not (the window presumes a frame sent only for want of a verdict, and a collision served late is one), the transmit FIFO is flushed and the frame is parked for a retry with the MessageID it carries: the partner never saw it, so there is no duplicate to mistake it for. It leaves through a later send point, after anything the policy engine has queued since, so that an answer inside the partner's AMS goes first (PD R3.2 §7.2). The first message of an AMS of ours is not retried over a message that opens the partner's, nor against SinkTxNG: the policy engine takes it back and begins the AMS again (policy-engine.md §6). The retry re-arms the policy engine's response timer, which was measuring from a transmission that never happened.
- **A second collision while one retry is parked** gives up on the newer frame, an answer, while the parked one is more likely the first message of an AMS of ours, which nobody repeats for us. The policy engine hears a transmit failure for the newer frame once the receive FIFO is drained, as for three retries: a frame is never dropped quietly, since the policy engine would wait on it or time what follows from a frame that never went out.
- **Three retries** of one frame and a fourth collision give up: the policy engine hears a transmit failure and escalates (policy-engine.md §7), once the partner's frames in the receive FIFO are delivered, since they came before anything it sends about the failure. A source that keeps talking over us is R2.0 and unlucky, or not reading Rp, and a Soft_Reset resynchronises faster than another round. The count belongs to the frame and starts at zero for the next one.
- **With nothing of ours in flight, or a software GoodCRC of ours given to the chip after the frame** (the answer to a repeat of Get_Source_Cap_Extended, the frame still awaiting its verdict), the collided frame was a GoodCRC, the chip's or ours: the partner started a retransmission before it got out and will send the frame again for the drain to acknowledge once more. The FIFO is flushed, nothing is retried.
- **A parked retry made obsolete** by what arrived is discarded by the policy engine: the first message of an AMS of ours as above, and a Request that collided with a re-advertisement is replaced by a fresh Request.

## 7. Resets and the revision

**Hard Reset**, sent or received: Type-C rebuilds the chip from a software reset (type-c.md §6), which empties both FIFOs, and the protocol layer clears all its state: the counters, the queued frame, the frame in flight, a parked retry, the refused-write state. Nothing from before the reset is delivered afterwards, since a frame from the old session would make the policy engine answer a partner that has already torn the session down. Verdicts from before the reset are not delivered either, nor a collision reported in the same burst (§3).

**Soft_Reset**, ours: the policy engine resets the counters before queueing it, so it goes out with MessageID 0; a software GoodCRC still on the wire is waited out as for any frame. The partner's: the counters are reset on arrival, before duplicate detection, and the queued frame and a parked retry go with them, since both carry a MessageID from the numbering the partner just abandoned. Neither touches the chip.

**Detach**, including the teardown a PPM_RESET does, clears the same state as a Hard Reset, the revision included.

**The revision**: every connection starts with us claiming PD R3.0, never more. As a sink every SOP frame from the partner is checked, duplicates included, and a lower revision in it drops ours to match; as a source only a Request is, the detection running on it (PD R3.2 §6.1.3.1), so a Get_Sink_Cap in its place is answered at our highest; the deprecated R1.0 code reads as R2.0. It only ratchets down: a partner that starts speaking R3.0 later in the connection does not lift us back, because the frames already sent committed us. A Soft_Reset keeps it, the partner being the same; a Hard Reset starts the detection over from R3.0 (PD R3.2 §6.1.3.1), before the chip is rebuilt so the retry count follows; a detach clears it. The negotiated revision reaches the wire through the headers the policy engine builds, never through the pinned GoodCRC header (§2); it also sets the chip's retry count (§1).

## 8. Timers and counts

| What | Value | Note |
|---|---|---|
| nRetryCount | 2, or 3 for an R2.0 partner | the chip's retries of an unacknowledged frame |
| collision retries | 3 | per frame, then a transmit failure |
| verdict wait | 15 ms | about twice three attempts of a 1.4 ms frame with tReceive each |
| software GoodCRC on the wire | 2 ms | no verdict for it |
| refused write retry | 5 ms | |
| refused write give-up | 250 ms | longer than the chip's post-swap refusal |
| pumps per tick | 8 | then the chip counts as unread |
| unread chip pumped again | 1 ms | 100 ms once the port has started over |
| unread chip given up | 50 ms | then Error Recovery |
| toggle gap | 40 ms | the chip's power-saving pause between cycles |
| VBUS comparator step | 420 mV | rounded inward: up for "above", down for "below" |
| comparator settle | 2 ms of the millisecond clock | at least 1 ms; Chromium EC waits 350 us |
| gap between measurements | 8 ms | from the end of one to the start of the next |
| window reads apart | 6 ms at most | three settles; past it the measurement fails |
| measurement grace past a deadline | 20 ms | from the request's first wait: the gap, a settle, two thresholds |
| failed Rp or threshold writes, or CC reads | 5 | a settle apart, then Error Recovery as a source |

## 9. Deliberately not implemented

- SOP' and SOP'': cable and VCONN communication. Never enabled in the chip.
- The chip's own Soft_Reset and Hard Reset automation: the policy engine owns resets.
- BIST: the chip has the carrier mode; nothing drives it.
- VCONN sourcing, and the over-current interrupt that goes with it.
- Wake-on-CC and the alert interrupt: masked.
