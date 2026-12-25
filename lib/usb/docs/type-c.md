# Type-C connector state machine

How `lib/usb` detects a partner, decides which role and CC pin to use, and notices the partner leaving. The code is `src/ucsi_ppm_tc.c`; it drives the FUSB302 through the PHY layer (`src/ucsi_ppm_phy.c`) and hands the attached port to the policy engine (`src/ucsi_ppm_pe.c`, documented separately). The USB Type-C PDF in this directory has the full state machine and timer tables; what is here is the part of it this code implements, the values it uses, and where it departs from the spec and why.

This document describes the intended behaviour. Where the code is known to differ, the difference is listed in [known-issues.md](known-issues.md), not here.

Terms:

- **OPM**: the host-side USB-C policy manager, the Linux `ucsi` driver, which this stack serves as the PPM. The UCSI side is in [ucsi-commands.md](ucsi-commands.md).
- **Rp, Rd, Ra**: the pull-up a source presents on CC, the pull-down a sink presents, and the termination on a cable plug's VCONN pin. The Rp current (USB default, 1.5 A or 3 A) tells a sink how much it may draw before a PD contract.
- **BC_LVL**: the FUSB302's two-bit reading of the voltage on the measured CC pin. On a source it says whether a partner's Rd is there and at what level; on a sink it says which Rp the source presents. The same code means different things in the two roles. The chip also flags a reading taken while the line carries BMC traffic; such samples are dropped in both roles.
- **Contract, parked AMS**: as defined in ucsi-commands.md: an explicit PD contract from PS_RDY until a detach, Hard Reset or PR_Swap ends it, and a message of ours the policy engine holds back until collision avoidance (§8) lets it go.
- **Product hooks**: the functions in `UcsiPpmConfig` for the hardware outside the chip: `gpio_write_vbus_source` (our 5 V onto VBUS), `gpio_write_vbus_discharge` (a pull-down on VBUS, optional), `sink_limits` (how much we may draw), `has_alt_power` (whether we survive losing the partner's VBUS). The product fills the equivalent `UsbPdConfig` fields in `applications/services/pd/pd.c`, which `lib/usb_v2/src/usb_pd.c` maps onto these; on the device they drive the BQ2579x charger.

## 1. States

| State | Meaning | Chip |
|---|---|---|
| Disabled | the connector presents nothing | terminations open, no toggle |
| Unattached | looking for a partner | the chip's toggle, its own detection loop, presents Rp or Rd and stops on a partner |
| AttachWait | the toggle stopped on a partner; debouncing before we commit | measured and transmit pin locked to the settled one; Rp on both pins as a source, Rd on both pins as a sink |
| Attached.SRC | partner attached, we source VBUS | Rp on the active pin, our VBUS on, PD enabled |
| Attached.SNK | partner attached, we draw from its VBUS | Rd, PD enabled |
| ErrorRecovery | a forced disconnect in progress | terminations open for tErrorRecovery |

The CC operation mode picks the toggle mode: Rp only, Rd only, DRP, or Disabled. It starts as the configured `initial_cc_operation_mode` (DRP on the device) and the UCSI SET_CCOM command changes the current value; the new mode is used whenever detection starts, and a change made while Unattached or Disabled restarts detection at once. The `drp_advertise_first` config field exists but nothing reads it: the chip's toggle decides which role it tries first.

## 2. Attach

1. **Unattached.** The toggle runs in the configured mode (source only, sink only, DRP) and is set to stop on Rd only, never on Ra alone: Type-C needs Rd before a source may leave Unattached, and an e-marked cable with nothing on its far end presents Ra, which would otherwise have the chip settle, fail the check below and restart every 160 ms for as long as the cable is in. A result that is not one of the four source/sink-on-CC1/CC2 outcomes (the Audio Accessory, Ra on both pins, is not supported) restarts the toggle.
2. **AttachWait.** The toggle result gives the pin and the role. The measured and transmit pin are locked to it and our termination written: Rp at the configured current (`source_rp_current`, 3 A on the device) on both pins as a source (Type-C R2.5 §4.5.2.2.8.1), Rd on both pins as a sink. A source does not drive VBUS yet, as 5 V on VBUS bleeds into the CC sense during the debounce. After tCCDebounce (100 ms, the spec's lower bound) a source commits or fails; a sink may also wait for VBUS, up to 500 ms from entry, after which the port goes back to Unattached as a failed attach.
3. **Commit as a source.** After the debounce BC_LVL must read the Rd level that matches our Rp: a partner with Rd on the other pin, an Ra-only adapter or a glitch fails here and the port goes back to Unattached. At Rp 3 A a live Rd sits near 1.68 V, above the 1.23 V where the chip's top code starts, so it reads the same code as "no Rd"; there the comparator, at the threshold for our Rp (§4), read together with BC_LVL, tells the two apart, and CC above it fails the attach. VBUS must be at vSafe0V (0.8 V), read through the comparator at the step under it, 0.42 V, or by the product's own reading where it has one (protocol.md §2). Our supply goes on in one switch-on transaction of the Power Path: CC is read on the settled comparator and the VBUS threshold written in one call, VBUS is read a settle later, the comparator goes back to CC, and once it has settled there CC is read again; our supply goes on in the pass of that read, the product's preparation for it last. The second read is there because a partner leaving while the comparator is on VBUS may raise no edge: at Rp 3 A BC_LVL reads an open pin as it reads Rd, and COMP then speaks for VBUS. Each CC read of the transaction is judged whole, one STATUS0, by itself: on a busy line (the activity flag) BC_LVL means nothing and VBUS is read again; else the Rd rules above apply to its BC_LVL and COMP for the Rp the comparator manager has on, and VBUS-OK high is VBUS present, whatever edges were heard before. A COMP edge while the comparator is off CC is not taken as a CC event. A CC or VBUS-OK event, or a vSafe0V reading older than 20 ms by the second CC read, counted from the VBUS read itself, starts the transaction over; no earlier answer is reused. A transaction to be made again names its next pass (at once), and its caller wakes for it, so it goes on without an outside event; the caller bounds the whole, and a pass woken past that bound gives no supply. A partner still driving VBUS, or our own from the session before, keeps the port in AttachWait, polled every 10 ms with the product's discharge path on and CC read again with each measurement; past tVBUSOFF (650 ms) the attach is given up through Error Recovery (§5). Then our VBUS is switched on (§9) and Rp stays on the connected pin alone. A supply that does not start ends the attach in Error Recovery (§5) as well.
4. **Commit as a sink.** VBUS from the partner must be present. The chip's VBUS-OK interrupt reports it while in AttachWait, and a fall there takes it back, so a VBUS that came and went inside the debounce is no attach; if VBUS rose earlier (while still Unattached, or before the chip was initialised, when no edge ever fires) the status register is read instead. The edge commits without another read: a source may send its capabilities a millisecond after VBUS. The current Rp advertisement is read here, since the chip only interrupts on a change; a read that fails or meets a frame does not hold the attach up and is repeated (§4).
5. **Attached.** The chip answers received PD frames with GoodCRC on its own; its header is given our power role and the policy engine's data role (at attach the data role follows the power role: source is DFP). PD reception is enabled with the transmit retry count set to 2 (nRetryCount for R3.x), and the policy engine is started in the matching role. The OPM gets Connect Change, Partner Changed and Power Operation Mode Change.

A failed attach, from AttachWait back to Unattached, raises no notification: the OPM never saw a partner.

## 3. The sink's current limit

While Attached.SNK the stack tells the product what it may draw, through `sink_limits`, every time the answer changes. One call carries the whole set: the current, the VBUS voltage it is for (from which the product sets its input voltage threshold; 0 while VBUS moves or is not known, which asks for the vSafe5V floor), the source tag, and a sequence number the product hands back through `ucsi_ppm_notify_sink_limits_applied` once the set is in force:

| Situation | Limit | Voltage | Source tag |
|---|---|---|---|
| from our Request to the source's PS_RDY, Reject, Wait or Not_Supported | before a rise in voltage iSnkStdby (500 mA), PD R3.2 §7.2.3; otherwise the lower of the limit before and the new Request's current, §7.3. Never more than before the Request: the source may move once it has the Request, and a lost Accept does not tell us it did not | the voltage when the Request keeps it, otherwise 0 | PdContract |
| a contract exists, whether or not an AMS is in flight | the negotiated operating current, or our own sink list's current at the contract voltage when that is lower: a list replaced since binds the draw even if the partner refuses the Request that follows it | the contract's | PdContract |
| the contract or the transition ended with VBUS still up (a Soft_Reset, a Hard Reset before the source has dropped VBUS, a PS_RDY that never came, a policy engine error), until a new contract or VBUS going away | the lowest of the ended contract's and the transition's limits: Rp still says SinkTxOk or SinkTxNG there, not a current | the contract's, 0 after a transition | PdContract |
| no contract otherwise, PD may still be negotiated | from the Rp advertisement: 500 mA for USB default, 1.5 A, 3 A | 0 | TypeC |
| the policy engine has given up on PD | the same Rp number | 0 | TypeCOnly |
| not attached as a sink | 0 | 0 | None |

Where these overlap, a reset in the middle of a transition or a second Request before the first is answered, the lowest limit wins, and our sink list's current at each voltage VBUS may be at caps it: every such voltage is kept, not only the lowest and the highest, and one our list no longer holds allows nothing. Past eight such voltages the limit is iSnkStdby. The limit is worked out again after every UCSI command, so a SET_PDOS that cuts the list binds at once, not with the next Request. A lower current after an Accept is owed within tSnkStdby (15 ms), and the source does not wait for it. The policy engine looks at the acknowledgement then and logs a warning when the set is not in force yet; there is nothing else it can do about it.

VBUS going away under a contract or a Request with no Hard Reset of ours on the way and no PR_Swap ends the contract and the Request (policy-engine.md §7): the source dropped it on its own, and the limit that comes back with VBUS is what Rp says, not the old contract's.

"Given up on PD" is the policy engine's conclusion that the partner does not speak it: a sink that spent its Hard Reset budget waiting for Source_Capabilities, a source whose Source_Capabilities were never answered. It is withdrawn if the partner speaks PD after all.

The tag matters to the product: the BQ2579x can raise its draw, up to the input limit, until the source sags, and a PD partner still negotiating sees that as a fault and Hard Resets. The product therefore allows the probe only with the TypeCOnly tag, and there, once the probe is on, it raises the limit of a USB default source to its own 3 A: such a source may be a charger good for amperes, and the device cannot ask it, as D+/D- do not reach the charger. A PC port or a hub good for 500 mA looks the same and gets the same 3 A ceiling. This is a deliberate choice: the probe is expected to settle at what the port gives, backing off as VBUS sags, and a lower ceiling would slow every charger that gives more. A port that instead trips its protection and drops VBUS has not been seen, nor has it been tried on hardware yet; if it turns up, the ceiling stays for the rest, and a source that drops VBUS several times within a set time while ICO probes it is to be held at 500 mA. That fallback is not implemented. USB default Rp is reported as 500 mA, the USB 2.0 figure, because the chip cannot tell a USB 3 port's 900 mA from it.

The Rp reading used here is the one Type-C trusts (§4). Until the first one the limit is 0: at attach, and after a PR_Swap to sink, the line may be carrying a frame.

## 4. Detach

**As a source** the question is whether the partner's Rd is still there, answered two ways:

- BC_LVL on a CC level interrupt, busy samples dropped: "no Rd" (CC pulled up to the Rp rail) or Ra range (CC near ground: a Type-A-to-C adapter or a bare cable plug that the toggle mistook for a sink) tears the session down. Except at Rp 3 A, where a live Rd reads as "no Rd" (§2) and only Ra counts.
- The chip's comparator: CC above a threshold tears the session down. The voltage a partner's Rd produces scales with our Rp, so the threshold is chosen per Rp and always written together with it; the chip's reset threshold would read a live partner at Rp 3 A as detached. After a write that moves it, and while a measurement of VBUS holds it, the comparator is read again once it has settled (protocol.md §2): an edge in between is not a detach.

**As a sink** VBUS alone is not the detach signal: a Hard Reset has the source drop VBUS and bring it back, and a PR_Swap has it dropped on purpose. Losing VBUS starts a clock instead, and the session is torn down when

- the debounced CC level says the source's Rp is gone too (the cable is out), or
- VBUS has not returned within 1925 ms, the longest a source may keep it away in a Hard Reset: tSafe0V for the fall, tSrcRecover, tSrcTurnOn for the rise, each at its maximum (PD R3.2 §7.1.3).

VBUS coming back stops the clock; if the policy engine is waiting for Source_Capabilities after a Hard Reset, its timer restarts from that moment, since a source may spend all of that before it advertises.

**The CC level on the sink side** is kept by Type-C alone, and only a reading of an idle line counts: the level and the activity bit come from one read of STATUS0. A reading taken mid-frame can say "no Rp", which would tear down a healthy connection in the middle of a negotiation, or 3 A from a source that offers 500 mA.

- The first level, at attach and once CC has settled after a PR_Swap to sink, is taken as read: there is nothing earlier to debounce against. A later one must hold for tPDDebounce (15 ms) before it replaces the trusted one.
- The chip raises an interrupt when the level changes, not when the line goes idle. So a look that meets a frame is repeated after 2 ms, and one whose read failed after 10 ms, until a read of an idle line succeeds.
- Until then no candidate settles, none of our own AMS starts under a contract with an R3.x partner (§8), and a level never read is unknown: no current, and not "Rp gone" for the detach above. The limit already given to the product stays.

**Teardown**, the same for every detach and failed attach: our VBUS off if we drove it; the chip re-initialised from a software reset rather than by undoing the session's writes one by one; the per-session CC state, the protocol layer's message counters and the negotiated PD revision cleared; the policy engine told; a sink path the OPM switched off with SET_SINK_PATH restored. A detach from Attached raises Connect Change, Partner Changed and Power Operation Mode Change. Then detection restarts: the toggle in the configured mode, or Disabled with the terminations opened explicitly, because the software reset leaves Rd on both pins, which is a sink, not a disabled connector. If the product did not take our VBUS off, detection does not restart over a supply still on the pin: the port goes through ErrorRecovery instead, the off is asked again (§9), and tErrorRecovery runs from when it lands.

## 5. Connector reset

The UCSI CONNECTOR_RESET command is Type-C ErrorRecovery, not a PD Hard Reset: a teardown as above, then both terminations opened and held open for tErrorRecovery (100 ms, the Linux tcpm value; the spec gives a 25 ms minimum and no maximum) before detection restarts. Opening them explicitly is what makes the partner see a disconnect: the software reset leaves Rd on both pins, and a source facing Rd has no reason to drop VBUS or Rp. Whether we may do this at all (a sink on the partner's VBUS with no other power would die) is the command layer's decision.

## 6. Hard Reset

A PD Hard Reset, sent or received, does not change the Type-C state: the port stays attached in its role, with the data role back at the default for it. It does rebuild the chip: the FUSB302's BMC receiver can come out of a Hard Reset reporting activity for a frame that never completes, for as long as the partner keeps retransmitting, and recovers the moment a software reset runs. So an attached port is re-initialised from a software reset and configured again as at attach, with the toggle left off. The protocol and policy layers handle the same event after Type-C.

## 7. PR_Swap

The policy engine has Type-C flip the role and state in the middle of a PR_Swap (`ucsi_ppm_tc_pr_swap_to_sink`, `ucsi_ppm_tc_pr_swap_to_source`), because the detach logic keys off them: when we assert Rd on the way from source to sink the comparator-based detach must stop applying at once, and when the partner's VBUS goes away on the way from sink to source the VBUS-loss clock must not start. Type-C writes the termination for the new role, and on the way to sink the roles in SWITCHES1 too; on the way to source those follow just before our PS_RDY. A write that fails there is Error Recovery: our PS_RDY must not reach a partner while the pin or the chip's GoodCRCs still speak for the old role. The policy engine switches our VBUS and its discharge path.

**The roles in SWITCHES1** sign every GoodCRC the chip sends. Every change of either role goes through `ucsi_ppm_tc_apply_header_roles`, which writes them and reads them back. If they are not there, the tick writes them again every 10 ms until they are. Outside a PR_Swap, such as at a DR_Swap, the role change stands meanwhile.

While a swap is in progress Type-C ignores the comparator; the raw BC_LVL source detach stays active. VBUS loss and the sink-side tick (CC debounce and detach evaluation) are set aside only in the stages where VBUS is off by agreement, from the Accept to the new source's supply; before the Accept a swap we merely asked for does not hide a cable pulled out. A VBUS fall passed over in those stages is remembered, and when the swap ends without the role change the status register is read again, every 10 ms until a read succeeds, so a VBUS that never came back starts the VBUS-loss clock then (VBUS coming back clears both). On the way from source to sink the policy engine starts the VBUS-loss clock itself when it asserts Rd, so that if the partner's PS_RDY and VBUS never come, tSrcRecover declares the detach once the swap has timed out, instead of leaving us attached to nothing.

## 8. Collision avoidance through Rp

PD R3.x replaced collide-and-retry with a licence the source grants through its Rp inside a contract: Rp 3 A means SinkTxOk, the sink may start an AMS; Rp 1.5 A means SinkTxNG, the sink may only answer. Type-C owns both halves:

- **As a sink**, `ucsi_ppm_tc_sink_tx_allowed` answers "allowed" unless Rp reads SinkTxNG inside a contract with an R3.x partner; before a contract Rp still means Type-C Current, and an R2.0 partner never moves its Rp. While a look at CC is owed (§4) the answer is "not yet". It reads the *undebounced* CC level: the spec gives a sink 5 ms to fall silent after the source asserts SinkTxNG, and a 15 ms debounce would open an AMS into a source that has already started one. Not requiring SinkTxOk is deliberate: a source that leaves Rp at USB default inside a contract would otherwise lock us out of renegotiating for the whole connection.
- **As a source**, with an R3.x partner and a contract, Rp is 1.5 A while an AMS of ours is parked or in flight (a DR_Swap, a PR_Swap, a re-advertise) and 3 A otherwise, including while we answer inside the partner's AMS. Before a contract, or with an R2.0 partner, Rp stays at the configured current, because that is still what it means to the partner. "Contract" is read from the negotiated voltage, latched at Accept rather than PS_RDY; the few milliseconds of difference are harmless, the partner being a PD sink mid-AMS by then. The comparator threshold moves with every Rp write (§4). The tSinkTx wait before a source's own AMS is the policy engine's, counted from the Rp write that succeeded.

## 9. Our VBUS supply

`src/ucsi_ppm_pwr.c` owns the product's VBUS switch and discharge path: Type-C and the policy engine ask it, and nothing else calls those hooks. It keeps what the pin is known to carry and holds these rules:

- Our supply goes on only onto vSafe0V, measured through the comparator in the pass of the switch, not trusted from an earlier measurement. A VBUS above it is someone else's: AttachWait keeps waiting with the discharge path on (§2), anywhere else it is Error Recovery (§5). The last pass is prepare, discharge off, look, switch. The product's preparation (`vbus_source_prepare`: on the device the converter's voltage and current) and the discharge path's off each wait for the product's bus, so VBUS and CC may move meanwhile; STATUS0 is read once more after both, the caller's deadline (tNewSRC in a PR_Swap, tSrcRecover's maximum after a Hard Reset) is checked again, and nothing that waits comes between that read and the switch but the product's own. It is judged like the reads before (§2): VBUS-OK means someone else's VBUS, an open CC or a busy line gives no supply, and the vSafe0V reading must still be within its 20 ms. vSafe0V itself is not asked again: with the discharge off a sink's leak may hold VBUS above 0.8 V, which is what the discharge was for. The off must be confirmed by the product. When it is not, or the look does not count, the discharge goes back on and the switch-on is made again from VBUS, inside its caller's bound.
- VBUS must be above 4 V within tSrcTurnOn (275 ms) of the switch, seen through the chip's VBUS-OK interrupt or, at the deadline, the comparator; otherwise Error Recovery.
- Once it was up, VBUS falling while our supply is on is a short or an overload, not a detach (that is the partner's Rd going, §4): Error Recovery.
- A refused switch is asked again until it takes, every 10 ms and after ten refusals once a second. The discharge path's offs and ons are counted apart, each until one of its own takes: a switch-on that is refused the off puts the discharge back on between its tries, and that neither speeds up the offs nor waits for them. A switch-on is not prepared while the off is not due. A port torn down asks for the off at once, the count begun again. While an off of the supply is owed no detection starts (§4) and Error Recovery waits for it. The discharge path is kept as asked for and as confirmed: a refused write, on or off, leaves it unknown, as it may have taken, so it is written again whichever way it is wanted, and our supply needs a confirmed off.
- The policy engine's voltage changes go through it, so the voltage on the pin is known: a source left above vSafe5V without a contract (a Soft_Reset after a 9 V contract, then a failed negotiation) is brought back by a Hard Reset (policy-engine.md §3).
- Any two of our source PDOs are told apart by the comparator, in the configuration and in SET_PDOS: no VBUS within 5% of the one passes PS_RDY's window for the other (protocol.md §2), both ways. 9 V and 7.5 V are, 9 V and 8.5 V are not. A list replaced under a contract may still hold a voltage the comparator cannot tell from the one on the bus; a Request for it is refused (policy-engine.md §3).

## 10. Chip configuration that failed

Every register write this layer makes to configure the chip goes through `tc_phy`. If one fails, the configuration is marked pending and the tick re-applies the whole of it for whatever state Type-C is in by then, every 10 ms for the first 10 attempts and once a second after them, until it lands (an attached port is rebuilt from a software reset as in §6). One warning is logged when the episode starts and one line when it ends. The Rp write, the roles in SWITCHES1 and the PR_Swap writes are outside this and have their own recovery (§7, §8).

## 11. Timers

| Timer | Value | Spec | Why this value |
|---|---|---|---|
| tCCDebounce | 100 ms | 100..200 ms | the lower bound; the AttachWait give-up covers the rest |
| AttachWait give-up (sink) | 500 ms | none | five debounces without VBUS means the attach was bogus |
| tVBUSOFF | 650 ms | 650 ms maximum | a source gives up waiting for vSafe0V |
| VBUS poll in AttachWait.SRC | 10 ms | none | |
| vSafe0V reading at switch-on | 20 ms at most | none | old by the second CC read; VBUS-OK edges restart it anyway, this bounds a late worker |
| switch-on after a Hard Reset | by 1000 ms after the drain | tSrcRecover 0.66..1 s | starts over included; then Error Recovery |
| tSrcTurnOn | 275 ms | 275 ms maximum | our VBUS up after the switch (§9) |
| supply off retry | 10 ms | none | |
| tPDDebounce | 15 ms | 10..20 ms | middle of the window |
| wait for VBUS to return (sink) | 1925 ms | tSafe0V 650 ms + tSrcRecover 0.66..1 s + tSrcTurnOn 275 ms | the upper bounds: a source may use all of each |
| tErrorRecovery | 100 ms | 25 ms minimum | the Linux tcpm value, with its field experience |
| configuration retry | 10 ms | none | |

All are measured against the host's millisecond clock; `ucsi_ppm_tc_next_timeout_ms` reports the nearest deadline so the service can sleep until it.

## 12. Deliberately not implemented

- Audio Accessory and Debug Accessory modes; a toggle result that is not a plain source or sink attach is ignored and the toggle restarted.
- VCONN: never sourced, so an e-marked cable's plug is never powered or talked to.
- Try.SRC / Try.SNK: which role a DRP ends up in is whatever the chip's toggle settled on.
- `drp_advertise_first`: accepted in the configuration and unused.
- Any Type-C current other than the configured Rp as a source before a contract; the UCSI SET_POWER_LEVEL Type-C Current field is not applied.
