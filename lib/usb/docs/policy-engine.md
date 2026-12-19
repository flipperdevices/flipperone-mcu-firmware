# Policy engine

How `lib/usb` negotiates a PD contract, swaps roles, answers the partner and recovers from errors. The code is `src/ucsi_ppm_pe.c`, which sits between the UCSI command layer ([ucsi-commands.md](ucsi-commands.md)) and Type-C ([type-c.md](type-c.md)) above it and the protocol layer below. The USB PD PDF in this directory has the state machines of chapter 8 and the timers of chapter 6; what is here is which of them this code runs, with what values, and where it departs from the spec and why.

This document describes the intended behaviour. Where the code is known to differ, the difference is listed in [known-issues.md](known-issues.md), not here.

Terms, beyond those of the two sibling documents: **AMS** is an Atomic Message Sequence, the exchange one side starts and the other answers (a Request and its Accept and PS_RDY, a swap and its Accept). **Ready** is SnkReady or SrcReady, the idle state inside a contract. **Type-C only** is the engine's conclusion that the partner does not speak PD. **The tick** is the pass the service runs on every chip interrupt and every deadline the engine reports; timers expire and parked requests go out from it. **Revision**: we claim PD R3.0 and never more; the protocol layer steps down to R2.0 for a partner that speaks it, and that revision decides which answers exist (§4). **Auto-GoodCRC**: the chip acknowledges received frames itself, with the roles from a register the engine keeps in step with its own.

## 1. States

| State | Waiting for | Timer |
|---|---|---|
| Idle | an attach | |
| SnkWaitForCapabilities | the source's Source_Capabilities | SinkWaitCap 465 ms, then Hard Reset |
| SnkWaitForAccept | Accept to our Request | SenderResponse 30 ms, then Hard Reset |
| SnkWaitForPsRdy | PS_RDY after the Accept | PSTransition 500 ms, then Hard Reset |
| SnkReady | nothing: contract as a sink | SinkRequest 100 ms when a Wait is being served; a parked request's give-up, 500 ms (§6) |
| SrcSendCapabilities | a Request to our Source_Capabilities | SourceCapability 150 ms between unacknowledged advertisements, nCapsCount (50) of them; SenderResponse 30 ms after an acknowledged one, then Hard Reset |
| SrcTransitionSupply | the Accept's GoodCRC and tSrcTransition, then the product's supply to report ready and VBUS to reach the new voltage, then PS_RDY and its GoodCRC | PSTransition 500 ms, then Hard Reset |
| SrcReady | nothing: contract as a source | tSinkTx 20 ms while a request is parked (§6) |
| SrcReadvertise | a Request to a re-advertisement inside a contract | SenderResponse 30 ms, then Hard Reset |
| SrcRecover | tPSHardReset with VBUS still on, then our VBUS down to vSafe0V, then tSrcRecover, then VBUS back on and the advertising starts | tPSHardReset 30 ms, tSafe0V 650 ms for the drain, then Error Recovery; tSrcRecover 760 ms |
| PendingHardResetSent | the chip to confirm our Hard Reset went out | 20 ms, then treated as sent |
| WaitForSoftResetAccept | Accept to our Soft_Reset | SenderResponse 30 ms, then Hard Reset |
| WaitForDrSwapResponse | the answer to our DR_Swap | SenderResponse 30 ms, then Hard Reset |
| WaitForPartnerSinkCaps | the answer to our Get_Sink_Cap (§5) | SenderResponse 30 ms, then back to Ready with the list empty |
| WaitForPartnerSourceCaps | the answer to our Get_Source_Cap as a source (§5) | SenderResponse 30 ms, then back to Ready with the list empty |
| PrSwapSnkSendSwap | the answer to our PR_Swap as a sink | SenderResponse 30 ms, then Hard Reset |
| PrSwapSnkWaitForSourceOff | the partner's PS_RDY saying its VBUS is off | PSSourceOff 800 ms, then Error Recovery |
| PrSwapSnkSourceOn | our VBUS up, then we send PS_RDY | PSSourceOn 480 ms, then Error Recovery |
| PrSwapSrcSendSwap | the answer to our PR_Swap as a source | SenderResponse 30 ms, then Hard Reset |
| PrSwapSrcTransitionToOff | tSrcTransition after the Accept, then our VBUS down to vSafe0V | tSrcTransition 27 ms; tSafe0V 650 ms, then Error Recovery |
| PrSwapSrcAssertRd | the chip to settle after the termination flip | 50 ms, then we send PS_RDY |
| PrSwapSrcWaitSourceOn | the partner's PS_RDY saying its VBUS is up | PSSourceOn 480 ms, then Error Recovery |
| Error | nothing: terminal until detach for a sink, with no contract; a source leaves it for Error Recovery in the next tick | |

SenderResponse is measured from the GoodCRC the partner answers our frame with, as the spec has it, so it is re-armed when the protocol layer reports the frame delivered; a frame that never gets a verdict still times out from when it was queued. A frame the protocol layer sends again after a collision re-arms the timer of the state that waits for its answer (SenderResponse, PSTransition on the source side, PSSourceOn after our PS_RDY, the advertisement spacing). The timers that run from the partner's own Accept or PS_RDY are not moved by either.

## 2. Contract as a sink

At attach the engine waits for Source_Capabilities. When they arrive it picks the product's preferred voltage (`config.sink_preferred_mv`, 12 V on the device) if the source offers it at the full current our sink capabilities ask for at it, the charger's best operating point counting for more than a few watts; otherwise the entry worth the most power that our own sink capabilities allow: Fixed PDOs only, at a voltage that appears in `config.sink_caps`, current the lower of what is offered and what we allow; on equal power the lower voltage wins (less step-down in the charger); if no offered voltage matches our list, position 1, the 5 V entry every source must publish, at the lower of its current and that of our own 5 V PDO. Variable, Battery and Augmented (PPS) supplies are never selected. The Request names that position with operating and maximum current both set to the chosen current, USB communications capable and no USB suspend. Accept then PS_RDY makes the contract; the operating current comes from the RDO we sent, which after a renegotiation is below the PDO's maximum.

Source_Capabilities are accepted and answered with a fresh Request in SnkWaitForCapabilities, in SnkReady (a source may re-advertise at any time) and in SnkWaitForAccept (our Request crossed its repeated advertisement, so it never heard ours). A Request the protocol layer was still retrying is discarded when a new advertisement arrives.

**Reject or Wait** to our Request: without a contract, back to waiting for Source_Capabilities, where SinkWaitCap decides, with no retry of our own; with one, the old contract stands, we return to SnkReady, and after a Wait the same Request is sent again tSinkRequest (100 ms) later, unless our sink list was replaced in between: the retry belongs to the list it was built from, and stands, tSinkRequest included, only when the new list selects the very same Request. A SET_POWER_LEVEL for the current the partner said Wait to is covered by that retry the same way and sends nothing of its own. A list replaced while our Request awaits its answer is selected against again from SnkReady, once the answer is in: after a Wait instead of the retry, after Accept and PS_RDY against the contract just made. When a replaced list cancels the retry and asks for nothing more than the contract, a command that started the Request hears Contract Negotiation Failure.

**One Request at a time**: a new Request first drops every Request of ours that has not left yet, queued, parked for a retry or given up on, so the Accept that follows can only be for the terms just written. The same goes for a DR_Swap, PR_Swap or Get_Sink_Cap of ours that new Source_Capabilities overtake before the chip took it: it is taken out of the queue, since written after the Request it would draw the answer the Request waits for.

**Renegotiation** (UCSI SET_POWER_LEVEL, SET_PDOS) sends a new Request from SnkReady: the same position at a different current, clamped to the PDO's maximum and to our own sink list's current at that voltage, or the position a replaced sink list now selects. A SET_POWER_LEVEL is refused when the PDO at the contract's position no longer carries the contract's voltage (the source re-advertised and our Request for it was refused): a current change must not move the voltage. It follows collision avoidance (§6).

**Type-C only.** A sink that spends its Hard Reset budget (3) waiting for Source_Capabilities concludes the partner is not PD capable and stays in SnkWaitForCapabilities with the timer off, drawing what Rp allows. Error would be wrong: a plain USB host is a good power source. The conclusion is withdrawn the moment the partner sends any PD message, with the Hard Reset budget and the wait for capabilities started afresh.

While Type-C reports VBUS lost (a Hard Reset in progress on the source side) SinkWaitCap does not run; it restarts when VBUS returns.

## 3. Contract as a source

At attach the engine advertises `config.source_caps`; in every PDO after the first the Device Flags (bits 29..22) go out as zero, reserved there (PD R3.2 Table 6.10), whatever the list holds. Sink_Capabilities are sent the same way. An advertisement the partner does not acknowledge is repeated 150 ms later, up to nCapsCount (50): that partner has no PD state to reset. One it acknowledges starts SenderResponse (30 ms), and a Request that does not arrive in time is a Hard Reset: that partner has a PD engine, and the reset, with its VBUS cycle (§7), is what brings it back. After nHardResetCount the outcome is the same as after nCapsCount, the partner is Type-C only. The first advertisement waits for our VBUS to be up: an external regulator needs tens of milliseconds, and a partner that hears capabilities with no VBUS behind them may ignore the whole exchange. A Request is checked against the list the partner holds, the last advertisement written to the chip, not against `config.source_caps`: SET_PDOS, SET_POWER_LEVEL and PPM_RESET change that at once, while their advertisement may still wait for tSinkTx. One for a position that list does not have, or asking more current than that PDO offers, gets Reject and leaves the state as it was: the old contract in SrcReady; none in SrcSendCapabilities, which becomes PE_SRC_Wait_New_Capabilities (PD R3.2 §9.2.3.13), where no timer of ours runs, the advertisement's SenderResponse included, until the sink's own timer, a Request it thinks better of, or a SET_PDOS, which advertises the new list at once, moves things on. One with other than one data object is ignored. A valid one gets Accept. The product's `power_supply_set` is called with the PDO's voltage and current tSrcTransition (27 ms) after the Accept's GoodCRC, or, when the chip reports none, after the verdict window (protocol.md §8) counted from the write of the Accept to the chip, a refused write or a retry after a collision included: a sink that has not heard the Accept is still drawing on the old terms. A refusal is a Hard Reset at once, the Accept being already out; a ready report from the product before the call is ignored. PS_RDY goes out when the product has reported the supply ready through `ucsi_ppm_notify_power_supply_ready` and VBUS, read through the chip's comparator, is within a volt of the new voltage (protocol.md §2), polled every 10 ms from the first; PSTransition (500 ms) bounds that wait. The contract is committed when PS_RDY has reached the partner, at its GoodCRC or, when the chip reports none, at the end of the verdict window counted from its write to the chip: until then `ucsi_ppm_get_contract` and the UCSI status report the terms still on the wire. A verdict counts only for the frame it names, the Accept's for tSrcTransition and the PS_RDY's for the contract: an answer may sit in the queue behind an earlier frame of ours. A Request that arrives while an advertisement of ours is still queued, refused by the chip or parked after a collision answers the list before it; that advertisement is taken back, so that it does not go out in the middle of the transition and draw a second Request, and is sent again from SrcReady.

A missing GoodCRC to Source_Capabilities before a contract is not an error: the advertisement is simply repeated, as a partner that never answers has no PD state to resynchronise and a Soft_Reset would only run the escalation up to Hard Reset against a device that is merely not PD. After nCapsCount advertisements without a Request the partner is Type-C only: VBUS stays up, Rp keeps advertising the configured current, no error. Any PD message from it withdraws the conclusion and the advertising starts over.

**Re-advertising** inside a contract (SET_POWER_LEVEL, SET_PDOS, the partner's Get_Source_Cap) follows the spec: the sink owes a Request within tSenderResponse, and a miss is a Hard Reset, not another advertisement; an advertisement it never acknowledges is a Soft_Reset, the pair being Connected (PD R3.2 §7.1). A bad Request to a re-advertisement gets Reject and keeps the old contract. The SET_POWER_LEVEL trim applies to every advertisement of the session, re-advertisements and the one after a reset included; attach and detach clear it, so a new partner sees the full list.

## 4. Answering the partner

A PD R3.x device answers every message it does not implement with Not_Supported; silence makes the partner's SenderResponse expire and escalate through Soft_Reset to Hard Reset, and phones send Get_Sink_Cap, Get_Revision, Get_Status and VDMs within milliseconds of a contract. So everything not handled below is answered: Not_Supported to an R3.0 partner, Reject to one at R2.0, where that opcode does not exist. Replies to our own requests (Accept, Reject, Wait, PS_RDY, Not_Supported, GoodCRC) and Ping are never answered, to avoid a ping-pong. A Structured VDM request gets its own header back with the command type set to NAK, so the initiator can match it; an Unstructured VDM gets Not_Supported from an R3.0 partner and silence from one at R2.0, where no answer to it exists; an unsolicited VDM response and anything addressed to the cable (SOP') get silence. Extended messages are refused by type before their payload is interpreted; the first chunk of one longer than a chunk is refused tChunkingNotSupported (45 ms) later, once the sender's chunking layer has given up on the rest (PD R3.2 §9.2.7), and not at all if a reset ends Ready meanwhile.

Answered in every state but Idle, Error and SrcRecover (§7), unless the row says otherwise:

| Message | Answer |
|---|---|
| Get_Sink_Cap | Sink_Capabilities from `config.sink_caps` |
| Get_Source_Cap | Source_Capabilities as we would advertise them (§3), as a sink too (a DRP may). As a source in Ready it is a re-advertisement: the sink owes a Request within SenderResponse (§3) |
| Get_Source_Cap_Extended | the R3.0 block: identity from `config.identity`, a battery-powered source with no external supply and no overload, PDP from the largest PDO of the product's source list rounded to the watt, a SET_POWER_LEVEL trim notwithstanding |
| Get_Status | the R3.0 block: powered from the partner while a sink contract exists, from the battery otherwise; temperature and events unsupported |
| Soft_Reset | Accept, then the negotiation restarts as after a Hard Reset |
| DR_Swap, in Ready | Accept if the OPM's SET_UOR allows (default yes), the data role flips, Partner Changed; else Reject. Outside Ready, dropped |
| PR_Swap, in Ready | Reject if the OPM's SET_PDR disallows swaps (default allows). As a source: Accept, then §5. As a sink: Accept only if `has_alt_power` says we survive losing the partner's VBUS, else Reject. Outside Ready, dropped |
| VCONN_Swap, in Ready | Reject: we never source VCONN |

Extended messages are sent only when they fit one chunk (26 bytes), which everything we answer does, and only in their R3.0 form: we never claim more than R3.0, so the fields R3.1 added are never sent.

## 5. Swaps we start

**DR_Swap** (SET_UOR): from Ready, DR_Swap goes out and the answer is awaited; Accept flips the data role, ours and the one in the chip's auto-GoodCRC; Reject, Wait and Not_Supported leave it; all four return to Ready. A timeout is a Hard Reset.

**PR_Swap sink to source** (SET_PDR Initiate Source): PR_Swap from SnkReady; Accept, then the partner's PS_RDY saying its VBUS is off. The PS_RDY is not taken on its word: our supply goes on only once the chip's comparator shows VBUS under vSafe0V, looked at every 10 ms for up to 150 ms, and a VBUS still up after that is Error Recovery. Once it is down the Type-C role flips to source before the chip reports VBUS gone, the old sink contract is dropped so Rp means Type-C Current again, Rp goes on the pin, our VBUS is switched on, and once VBUS-OK is seen and a 50 ms settle has passed (the chip's TX path is not trusted right after a termination flip) our PS_RDY goes out. Source_Capabilities follow on the normal 150 ms cadence, not back to back with PS_RDY.

**PR_Swap source to sink** (SET_PDR Initiate Sink, or the partner's PR_Swap accepted): Accept comes before the supply goes off, so a sink that loses VBUS before it hears Accept has no reason to wait: the supply stays on for tSrcTransition (27 ms) after the GoodCRC to our Accept, or after the partner's Accept arrived, as for a Request (§3). Then our VBUS is switched off and the discharge path on, VBUS is polled until it is below vSafe0V (0.8 V) within tSafe0V (650 ms), Rd is asserted with the Type-C role flipped to sink and Type-C's VBUS-loss clock (type-c.md §4) started, and after the settle our PS_RDY goes out and the partner's is awaited. The partner's PS_RDY starts a fresh sink negotiation with a fresh Hard Reset budget. A VBUS that will not drain, or a comparator that cannot be read, is Error Recovery: the supply does not go back on a VBUS nobody has seen at vSafe0V. So is a termination the chip did not take, in either direction: no PS_RDY from behind Rp, no supply from behind Rd.

In either direction, from the Accept on, what else goes wrong is Type-C Error Recovery (type-c.md §5), as PD R3.2 §9.2.20 has it, never a Soft_Reset: the partner's PS_RDY not coming within PSSourceOff or PSSourceOn, our VBUS not coming up within PSSourceOn, our PS_RDY never acknowledged, a message with no place in the swap (§7). The OPM hears of a swap it started as CC Communication Error (ucsi-commands.md §4).

The OPM is told of a completed swap (Power Direction Changed, Partner Changed) together with the first contract in the new role, not at the swap itself: the Linux driver reads the status back at once and treats "direction changed, no PD contract" as a failed swap. If the partner turns out not to speak PD in the new role, the notification goes out when that conclusion is reached.

**The partner's capabilities** (PD R3.2 §9.2.3.12 PE_SRC_Get_Sink_Cap, §9.2.20.9.1 PE_DR_SNK_Get_Sink_Cap, §9.2.20.7.1 PE_DR_SRC_Get_Source_Cap): once a contract is in place, from Ready, Get_Sink_Cap goes out in either role if the partner's sink list has not been asked for yet, gated and parked like a swap (§6) but only while nothing of the OPM's is parked; a request of the OPM's replaces a parked query, and the query is asked again once Ready is idle. As a source, a Sink_Capabilities answer whose first PDO, the 5 V Fixed one, has Dual-Role Power set (PD R3.2 Table 6.9; §7.17 makes such a sink answer Get_Source_Cap) is followed by Get_Source_Cap; with the bit clear, or with no answer, the source list stays empty and nothing more is asked. The Source_Capabilities that answers it is stored as the partner's list; as a source we neither evaluate it nor send a Request. As a sink the partner's source list is the last Source_Capabilities it advertised (§2); nothing is asked for it. Each query goes once: the answer fills its list, and the list stays empty for the rest of the attach when the partner answers Not_Supported or Reject (the spec's states end only on the answer or SenderResponseTimer; a refusal, §6.3.16, is taken the same way), when SenderResponseTimer expires, or when the parked query is dropped (§6). Those take the engine back to Ready with no reset and nothing said to the OPM. A Get_*_Cap with no GoodCRC is a Soft_Reset like any frame of ours, and a message with no place in the query, an Accept or a Wait included, is a Protocol Error (§7); both leave the list empty. A Hard Reset clears both lists and asks again after the next contract; a PR_Swap to source clears the source list, the advertisement it came from being over. Source_Capabilities received while our Get_Sink_Cap as a sink awaits its answer end the query: the advertisement is evaluated as usual (§2) and the sink list is asked for again after the new contract. GET_PDOS reports the lists (ucsi-commands.md §7).

## 6. Collision avoidance and parked AMS

Only the first message of an AMS of ours is gated; answers inside the partner's AMS, Soft_Reset and Hard Reset are not. A request that may not go yet is parked before any state changes or timer starts (a message merely held in the transmit queue would time out while waiting): the command that asked completes, and the request goes out from the tick when it may. The Error state never returns to Ready, so nothing is parked there (the command fails) and what was parked on the way in is dropped with the OPM told. There is one slot: a request parked while another waits takes its place and the OPM is told the first was lost, except that our own capability query gives way quietly and is asked again later (§5).

- **Sink**: allowed when Type-C reads the source's Rp as anything but SinkTxNG (type-c.md §8). The parked request goes out on the CC level interrupt that brings Rp back; if that has not happened 500 ms after the parking (the spec has no timer here; a source that leaves Rp at 1.5 A would otherwise hold the request for the life of the connection) the request is dropped and the OPM told (ucsi-commands.md §5). The clock runs from Ready: a request parked behind the source's own negotiation (below) starts its 500 ms when that negotiation is over.
- **Source**, with an R3.0 partner: parking is the rule. Parking drops our Rp to SinkTxNG, and the request goes out once tSinkTx (20 ms, the spec's maximum, taken as a floor) has passed from then. With an R2.0 partner Rp is not a signal and the request goes at once.

One request is parked at a time; a newer one replaces it. What can be parked: a renegotiation, a DR_Swap, a PR_Swap in either direction, the Request repeated after a Wait, a re-advertisement, a re-selection after SET_PDOS, a capability query of ours (§5), which takes the slot only while nothing of the OPM's holds it: a newer request of the OPM's replaces it and the query is asked again later, while a query dropped as below is not retried, its list stays empty and the OPM hears nothing. A swap of ours as a sink that crosses the source's repeated Source_Capabilities is parked too: the source's AMS wins and ours is replayed from the new contract. A replay whose preconditions are gone (the partner renegotiated or detached meanwhile) is dropped and the OPM told; so is one wiped by a Hard Reset. A capability query of ours is dropped the same way, quietly.

## 7. Resets

**Soft_Reset**, ours: sent when the protocol layer exhausts its retries inside a contract or a negotiation (from Ready, WaitForAccept, WaitForPsRdy, TransitionSupply, Readvertise, WaitForDrSwapResponse); the protocol layer's counters are reset first so it goes out with MessageID 0. Accept restarts the negotiation (below); Reject, Wait or no answer within SenderResponse is a Hard Reset. Retries exhausted during the Soft_Reset itself or during any step of a PR_Swap go straight to Hard Reset, except our PS_RDY in a swap, which is Error Recovery (§5). The partner's Soft_Reset is accepted in any state but SrcRecover. A Soft_Reset touches neither the chip nor VBUS.

**Hard Reset**, ours: the chip is asked to send the signalling and the engine waits for its confirmation, at most 20 ms (tHardResetComplete is 5 ms, the rest is tick latency); without it the reset is treated as sent, since a chip that was mid-way through failed I2C transactions may never report it. A Hard Reset is sent while the counter is at most nHardResetCount (2), three in all (PD R3.2 §9.2.4.8, Table 7.11); past that the engine goes to Error, except a sink waiting for Source_Capabilities and a source whose advertisements draw no Request, which go Type-C only instead (§2, §3). A contract resets the counter. The partner's Hard Reset does not count.

**The restart**, after a Soft_Reset accepted either way or a Hard Reset sent or received: the contract, the received PDOs, a pending Request retry and a parked AMS are dropped (the OPM hears of the parked one, a capability query of ours excepted, and of an AMS of its own cut short, as ucsi-commands.md §4 says; a Hard Reset is PD Reset Complete), the data role returns to the default for the power role after a Hard Reset (a Soft_Reset keeps the roles), and a source re-advertises at once while a sink waits for Source_Capabilities. A Hard Reset has Type-C rebuild the chip first (type-c.md §6) and the protocol layer flush its queues. As a source it also cycles the supply, which is what resets the partner: tPSHardReset (30 ms) after the Hard Reset signalling, the sink's time to prepare for the loss, VBUS goes off (VCONN we never drive), VBUS is drained to vSafe0V as in a PR_Swap (one that does not get there within tSafe0V is Error Recovery), after tSrcRecover (760 ms) it comes back, and the advertising starts with the first SourceCapability tick that finds the supply up. The partner's messages during the cycle are ignored. As a sink, the loss of VBUS during the partner's recovery is not a detach (type-c.md §4).

**Protocol Errors** (PD R3.2 Table 7.1, §9.2.5): a message with no place in the AMS under way is a Soft_Reset; while the power is in transition (SnkWaitForPsRdy, SrcTransitionSupply) or during a Soft_Reset of ours it is a Hard Reset; during a PR_Swap from the Accept on it is Error Recovery (§5). In Ready an answer with nothing asked (Accept, Reject, Wait, PS_RDY) is the same Soft_Reset, while Not_Supported there is handled, as the spec says. The message that caused the reset is not answered. The message a state waits for, a Soft_Reset and a repeated Source_Capabilities are never out of place. Before the first message of an AMS of ours is acknowledged the partner never saw it (§9.2.5.1.1): a message of its own is handled as from Ready and answered, and ours goes out again after the partner's AMS (protocol.md §4). The same holds when the partner's frame arrives in place of the GoodCRC to the first message of ours; in place of the GoodCRC to any other frame it cuts the AMS short, the Protocol Error above at the state's price.

**Error** is terminal until detach: nHardResetCount exhausted outside SnkWaitForCapabilities and SrcSendCapabilities, a Request we cannot build (no usable PDO), Source_Capabilities we cannot build (an empty source list), a Request for an advertised PDO that is not Fixed, a frame the protocol layer will not queue, a chip that refuses to send a Hard Reset. The OPM sees it only through the lack of a contract. A sink stays in it, drawing no more than its last contract allowed (type-c.md §3). A source does not: its VBUS may be at a contract's voltage with nobody left to answer the partner's Hard Reset, so the next tick takes the port through Type-C Error Recovery, supply off.

## 8. Timers

| Timer | Value | Spec | Note |
|---|---|---|---|
| tTypeCSinkWaitCap | 465 ms | 310..620 ms | nominal |
| tSenderResponse | 30 ms | 27..50 ms (R3.2 Table 7.9) | from the partner's GoodCRC |
| tPSTransition | 500 ms | 450..550 ms | both roles |
| tSrcTransition | 27 ms | 25..35 ms | from the Accept's GoodCRC, or the end of the verdict window that opens with its write to the chip |
| tChunkingNotSupported | 45 ms | 40..50 ms | |
| tTypeCSendSourceCap | 150 ms | 100..200 ms | nominal |
| tSinkRequest | 100 ms | 100 ms minimum | |
| nCapsCount | 50 | 50 | |
| nHardResetCount | 2 | 2 | |
| Hard Reset confirmation | 20 ms | tHardResetComplete 5 ms | plus tick latency |
| tPSSourceOff | 800 ms | 750..920 ms | from the GoodCRC of the Accept we send, or the Accept we receive |
| tPSSourceOn | 480 ms | 390..480 ms | |
| tPSHardReset | 30 ms | 25..35 ms | nominal |
| tSafe0V | 650 ms | 650 ms maximum | the partner's PSSourceOff still outlasts it |
| tSrcRecover | 760 ms | 660..1000 ms | the value Linux tcpm uses |
| swap settle | 50 ms | none | chip TX path after a termination flip |
| sink parked AMS give-up | 500 ms | none | |
| tSinkTx | 20 ms | 16..20 ms | the maximum, as a floor |

The states that watch VBUS (our VBUS coming up or draining in a PR_Swap, the new voltage in SrcTransitionSupply, the drain in SrcRecover) poll the chip every 10 ms; everything else is event-driven, and `ucsi_ppm_pe_next_timeout_ms` reports the nearest deadline.

## 9. Deliberately not implemented

- Variable, Battery and Augmented (PPS) supplies: never advertised, never selected.
- EPR, and the R3.1 fields of the extended blocks; the revision we negotiate caps what we send.
- Multi-chunk Extended messages, Alert, Get_Battery_Cap/Status, Get_Manufacturer_Info, Get_Revision, Get_Country_*: Not_Supported.
- VDM discovery and alternate modes: every Structured VDM request is NAKed.
- VCONN_Swap: rejected.
- Temperature and event reporting in Status: declared unsupported rather than guessed.
