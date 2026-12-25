# UCSI register interface and commands

How the UCSI (USB Type-C Connector System Software Interface) command layer of `lib/usb` behaves. In UCSI terms `lib/usb` is the PPM, the Platform Policy Manager that owns the port; the OPM, the OS Policy Manager that drives it, is the Linux `ucsi` driver on the host CPU. The code is `src/ucsi_ppm_cmd.c` for the commands and `src/ucsi_ppm.c` for the register file. Field layouts and bit offsets are not repeated here: the UCSI 3.0 PDF in this directory has them, and the `#define`s at the top of `ucsi_ppm_cmd.c` are the ones the code uses. What is here is where the implementation stops short of the spec or departs from it, and why.

This document describes the intended behaviour. Where the code is known to differ, the difference is listed in [known-issues.md](known-issues.md), not here.

Terms used throughout:

- **Contract**: an explicit PD contract, from the PS_RDY that establishes it until a detach, a Hard Reset or a PR_Swap ends it. An AMS in flight (a swap, a re-advertise, a new Request) does not end it: the status keeps reporting it, and a command that needs the contract while an AMS is in flight is parked (§5), not refused.
- **Other power**: the product can run without the partner's VBUS. The product answers through the `has_alt_power` hook (`applications/services/pd/pd.c`).
- **`usb_pd_reset`**: the PD service's out-of-band reset of the whole stack, called by the product when its PD configuration changes (`pd_handle_reset_config` in `pd.c`). The UCSI PPM_RESET is the OPM's narrower counterpart, see §7.
- **SinkTxOk**: as a sink we may start an AMS only when the source holds its Rp at SinkTxOk (PD R3.x collision avoidance); as a source we must first switch our own Rp to SinkTxNG and hold it there for at least tSinkTx (20 ms) before we start one. See §5.

## 1. Register file

One 528-byte array laid out as UCSI 3.0 Table 4-1: VERSION reads 0x0300; CCI, CONTROL, MESSAGE_IN and MESSAGE_OUT are at the spec offsets; bytes 3, 271 and 527 are reserved. `ucsi_ppm_register_write` refuses any range touching VERSION, CCI or MESSAGE_IN, drops bytes written to the reserved offsets silently, and runs the command synchronously inside the call when the write starts at CONTROL byte 0 and leaves a non-zero opcode there. After the command the protocol layer's transmit queue is flushed, so a message the command queued goes out as soon as collision avoidance allows (§5) rather than at the next tick.

The I²C window, the interrupt and the Linux side are in [docs/protocols/HostI2C.md](../../../docs/protocols/HostI2C.md#ucsi). Between that window and the core sits the PD service (`lib/usb_v2`), which keeps an image of the register file, a copy in RAM that host reads are served from. It accepts host writes only inside CONTROL and MESSAGE_OUT, and takes the write that covers the last byte of CONTROL as the doorbell. On the doorbell the service's worker thread, the one that runs the whole PD stack, pushes MESSAGE_OUT into the core before CONTROL, so parameters are in place when the opcode triggers dispatch; gating on the last byte keeps a byte-at-a-time host from starting a half-written command. The PPM-owned fields (VERSION, CCI, MESSAGE_IN) are copied back into the image before the host interrupt is raised, so a CCI read made on the interrupt sees the finished state.

## 2. Command processing

Every command completes synchronously inside dispatch. Nothing is queued, Busy is never set, there is no asynchronous completion. A command that needs the partner (a swap, a new Request) only starts the exchange; the OPM follows a success through the connector change notifications of §4. A partner's Reject, Wait or Not_Supported to a swap or Request the OPM started raises the Error connector change with Partner Rejected Swap or Contract Negotiation Failure in Error Information (§3), so the OPM does not have to wait out its own timeout.

Every command except ACK_CC_CI clears CCI to 0 first, including a Connector Change Indicator the OPM has not acknowledged yet; the Connector Status Change bitmap behind it survives, and the completion sets the indicator again while it holds enabled bits (§4). The handler then sets:

| Bit   | Indicator                  | Set by                                                                        |
|------:|----------------------------|-------------------------------------------------------------------------------|
|  1..7 | Connector Change           | a connector change (§4), asynchronously; the field holds 1, our only connector |
| 8..15 | Data Length                | commands that fill MESSAGE_IN                                                 |
|    25 | Not Supported              | unknown opcode, SET_SINK_PATH without a hook, CONNECTOR_RESET with Data Reset |
|    26 | Cancel Completed           | CANCEL                                                                        |
|    27 | Reset Completed            | PPM_RESET, alone                                                              |
|    29 | Acknowledge Command        | ACK_CC_CI, stays until the next command                                       |
|    30 | Error                      | any failed command, see §3                                                    |
|    31 | Command Completed          | every command except PPM_RESET and ACK_CC_CI                                  |

A failure is Command Completed plus Error; Not Supported is Command Completed without Error. A connector change raised by the command itself (CONNECTOR_RESET tears the session down synchronously) keeps its indicator under the command's result.

**ACK_CC_CI** does not clear CCI; it removes what it acknowledges. Command Completed Acknowledge clears Command Completed, Data Length, Not Supported, Error, Cancel Completed and Busy; Connector Change Acknowledge clears the Connector Change Indicator. Both may come in one command, the rest of CCI stays. The Acknowledge Command Indicator is set on top because the Linux driver blocks on it after every ACK it sends, although the spec lists it as optional. The ACK does not touch Error Information (§3).

**Host interrupt after a command.** For every command but two the interrupt is raised when Command Completed Notification Enable (SET_NOTIFICATION_ENABLE bit 0) is set in the mask as it was either before or after the command, so a command cannot silence its own completion. The two exceptions always raise it: PPM_RESET, which clears the mask and would otherwise never be seen to finish, and ACK_CC_CI, because the ACK that confirms a SET_NOTIFICATION_ENABLE which turned notifications off is itself waited for.

**Connector Number.** SET_PDOS accepts 1 or 0, the "all connectors" form the command defines. Every other connector-scoped command (CONNECTOR_RESET, GET_CONNECTOR_CAPABILITY, GET_CONNECTOR_STATUS, GET_PDOS, GET_CURRENT_CAM, GET_CABLE_PROPERTY, SET_UOR, SET_PDR, SET_CCOM, SET_POWER_LEVEL, SET_SINK_PATH) accepts 1 only, checked before anything else about the command.

**Host policy** is what the OPM has set: the CC operation mode, whether to accept DR_Swap and PR_Swap, the sink path, the PDO lists of SET_PDOS and the source cut of SET_POWER_LEVEL. It outlives the session it was set in, except the cut, which belongs to the session. What each reset clears:

| Reset | Host policy | Parked AMS | Contract and session | Chip and VBUS |
|---|---|---|---|---|
| PPM_RESET | back to the product's defaults; a partner in a contract hears a list that changed (§7) | an OPM swap or renegotiation not sent yet dropped quietly, a Request the OPM's command made waiting out a Wait, or answered by a Wait after the reset, included | kept | untouched |
| `usb_pd_reset` | back to the product's defaults; a CONTROL write not yet served is dropped (integration.md §5) | dropped, reported with the detach (§5) | ended as by a detach | chip re-initialised, our VBUS off |
| CONNECTOR_RESET | kept | dropped, reported (§5) | ended through Type-C Error Recovery | CC opened, our VBUS off |
| detach | kept, the SET_POWER_LEVEL cut cleared | dropped, reported (§5) | ended | chip re-initialised, our VBUS off |
| Hard Reset | kept | dropped, reported (§5) | contract ended, data role back to the default | chip rebuilt; as a source VBUS cycled (policy-engine.md §7) |
| Soft_Reset | kept | dropped, reported (§5) | contract ended, roles kept | untouched |

## 3. Errors

A failed command stores one bit of the 16-bit Error Information (UCSI 3.0 Table 6-48), replacing what was there; an Error connector change (§4) adds its bit, so the OPM reads every failure since it last read. GET_ERROR_STATUS returns it with 14 zero vendor bytes and clears it; PPM_RESET clears it. ACK_CC_CI does not: the Linux driver acknowledges a failed command first and sends GET_ERROR_STATUS after (§6), so clearing on ACK would hand it 0 every time.

| Bit | Error                       | Produced by                                                                                                                              |
|----:|-----------------------------|------------------------------------------------------------------------------------------------------------------------------------------|
|   1 | Non-existent Connector      | Connector Number other than 1 (other than 0 or 1 for SET_PDOS) in a connector-scoped command (§2)                                          |
|   2 | Invalid Command Parameters  | SET_CCOM with an empty mode set or Disabled without `supports_disabled_state`; SET_UOR/SET_PDR with both Initiate bits, SET_PDR all zero; SET_POWER_LEVEL without a contract in the role its Source/Sink bit names; GET_PDOS out of range; GET_CABLE_PROPERTY without a partner; a bad or out-of-order SET_PDOS list |
|   4 | CC Communication Error      | a parked message was lost (§5); the protocol layer's queue was full; GET_PDOS for partner PDOs without a contract or an advertisement      |
|   5 | Dead Battery                | CONNECTOR_RESET or SET_PDR Initiate Source as a sink without other power; for a parked swap raised with the Error change (§4)                                                                 |
|   6 | Contract Negotiation Failure | the partner refused a Request that SET_POWER_LEVEL or SET_PDOS started (raised with the Error change, §4)                              |
|   9 | Partner Rejected Swap       | the partner refused a swap that SET_UOR or SET_PDR started (raised with the Error change, §4)                                            |
|  10 | Hard Reset                  | a Hard Reset ended an AMS the OPM started (raised with the Error change, §4)                                                             |
|  11 | PPM Policy Conflict         | SET_UOR/SET_PDR without a contract in the role the swap starts from; SET_POWER_LEVEL as a source whose cap drops the 5 V PDO, or as a sink whose contract PDO is no longer in the offer or no longer at the contract's voltage, or with a current under the product's minimum; a sink PDO under that minimum; the product refused a PDO list |
|  14 | Set Sink Path Rejected      | SET_SINK_PATH while not sinking, off without other power, or refused by the product                                                      |

Unrecognized Command is never stored: an unknown opcode answers Not Supported, not Error.

A message the command queues is refused only by a full protocol-layer queue (four frames), which fails the command with CC Communication Error; a list SET_PDOS carried is in place regardless. A frame lost on the wire is retried by the protocol layer and, failing that, ends in a Soft_Reset or Hard Reset, long after the command completed. A Hard Reset is reported as PD Reset Complete, with Error and the Hard Reset bit when it ended an AMS the OPM started; a Soft_Reset that ends one is Error with CC Communication Error (§4).

## 4. Connector change notifications

Type-C and the policy engine call `ucsi_ppm_notify_connector_change(ppm, bits)`. It ORs the bits into the Connector Status Change bitmap that GET_CONNECTOR_STATUS reports and clears on read, and, only when the bits intersect the SET_NOTIFICATION_ENABLE mask, stamps connector 1 into the CCI Connector Change Indicator without touching the other CCI bits and raises the host interrupt (bits 1..15 of the mask are the same positions as the bits of the bitmap, except that the mask has Sink Path Status Change at bit 16 while the bitmap has it at bit 13; nothing raises that bit, so the gate is a plain AND today). The bitmap accumulates whether or not the interrupt goes out and whatever commands follow, so a polling OPM misses nothing; a command wipes the indicator with the rest of CCI (§2), and its completion sets it again while enabled bits are unread, so an OPM that sent a command before it saw the interrupt still learns of the change. An ACK_CC_CI with Connector Change Acknowledge that finds enabled bits still unread in the bitmap answers with the indicator set again (UCSI 3.0 §5 has one notification at a time, the next after the acknowledge): a change raised while the OPM was busy with the previous one is not lost with the interrupt the OPM ignored. The Linux driver drops a connector change interrupt while one is pending and clears its pending flag just before it sends the acknowledge, so it takes the indicator in the acknowledge's CCI as a new event. A change the mask keeps quiet leaves CCI alone too: the Linux driver sends PPM_RESET with every notification off and then expects a CCI with nothing but Reset Completed.

| Event                                                           | Bits                                                                                                   |
|-----------------------------------------------------------------|--------------------------------------------------------------------------------------------------------|
| Attach, and detach from Attached (a failed attach raises nothing) | Connect Change, Partner Changed, Power Operation Mode Change                                           |
| Contract established, either role                               | Power Operation Mode Change, Negotiated Power Level Change; plus Power Direction Changed and Partner Changed when it is the first contract after a PR_Swap |
| Contract ended by a Soft_Reset, a Hard Reset, a policy engine error or VBUS lost as a sink (policy-engine.md §7); not by a PR_Swap or a detach | Power Operation Mode Change, Negotiated Power Level Change |
| PR_Swap done, then the partner proved not PD capable in the new role (the policy engine gave up waiting for Source_Capabilities or a Request) | Power Direction Changed, Partner Changed, later than ideal, but within the OPM's 5 s swap wait |
| DR_Swap accepted, ours or the partner's                         | Partner Changed                                                                                        |
| Source_Capabilities inside a sink contract with a list other than the contract's | Supported Provider Capabilities Change; the renegotiation that follows raises its own bits |
| The partner's Rp settles at another Type-C Current while we sink without a contract | Power Operation Mode Change                                                               |
| Parked AMS lost (§5)                                            | Error, with CC Communication Error in Error Information                                                |
| Partner refused a swap or Request the OPM started (a Wait to a Request is asked again after tSinkRequest first, and the retry's answer counts) | Error, with Partner Rejected Swap or Contract Negotiation Failure |
| Hard Reset completed, ours or the partner's                     | PD Reset Complete; plus Error with the Hard Reset bit when it ended an AMS the OPM started              |
| A Soft_Reset, or the Error Recovery a failed PR_Swap ends in (policy-engine.md §5), ended an AMS the OPM started | Error, with CC Communication Error in Error Information |

Nothing raises External Supply Change, Attention, Supported CAM Change, Battery Charging Status Change or Sink Path Status Change (SET_SINK_PATH is the OPM's own doing, and the detach that restores the path raises Connect Change anyway).

## 5. Parked AMS

A command that needs a message sent (SET_UOR, SET_PDR, SET_POWER_LEVEL, and SET_PDOS when the new list changes the contract) does not wait for collision avoidance or for an AMS already in flight: the policy engine parks the first message of the AMS and the command completes at once. A sink's parked message goes out when the source's Rp shows SinkTxOk; a source with a PD R3.x partner parks every AMS of its own for tSinkTx (20 ms) after dropping its Rp to SinkTxNG, so for a source the parking is the rule, not the exception. Only one AMS of whatever kind is parked at a time. A later command of the same kind (SET_UOR for SET_UOR, SET_PDR for SET_PDR, SET_POWER_LEVEL as a sink for itself) replaces a parked one quietly, also when it needs nothing sent, being in the role already: the OPM replaced its own request. A request of another kind that takes the slot drops the parked one as lost (below).

A parked message can be lost: the source never shows SinkTxOk within the give-up window (500 ms), a Soft_Reset or Hard Reset wipes the session, the partner detaches, or the preconditions checked when the command ran are gone by the time it can be sent (the partner renegotiated). The OPM was already told the command completed, so every loss stores CC Communication Error and raises the Error connector change; a capability query of the engine's own (policy-engine.md §5) is parked the same way and lost quietly.

## 6. Order of a typical Linux session

The kernel the device ships with (`drivers/usb/typec/ucsi/ucsi.c`) does this; another driver may differ.

1. Reads VERSION; non-zero means a PPM is present.
2. PPM_RESET, polls for Reset Completed.
3. SET_NOTIFICATION_ENABLE with Command Completed only, then GET_CAPABILITY, GET_CONNECTOR_CAPABILITY and GET_CONNECTOR_STATUS, each followed by ACK_CC_CI. GET_PDOS for our own PDOs only if GET_CAPABILITY advertised the PDO Details bit.
4. SET_NOTIFICATION_ENABLE with the connector change bits it wants.
5. On a connector change: GET_CONNECTOR_STATUS, which clears the bitmap, then ACK_CC_CI with Connector Change Acknowledge. With a PD contract it repeats GET_CONNECTOR_CAPABILITY for the Partner PD Revision field; GET_PDOS for the partner only with the PDO Details bit, GET_CABLE_PROPERTY only with the Cable Details bit.
6. On a failed command: ACK_CC_CI first, then GET_ERROR_STATUS.

## 7. Commands

Opcodes handled: PPM_RESET, CANCEL, CONNECTOR_RESET, ACK_CC_CI, SET_NOTIFICATION_ENABLE, GET_CAPABILITY, GET_CONNECTOR_CAPABILITY, SET_CCOM, SET_UOR, SET_PDR, GET_CURRENT_CAM, GET_PDOS, GET_CABLE_PROPERTY, GET_CONNECTOR_STATUS, GET_ERROR_STATUS, SET_POWER_LEVEL, SET_SINK_PATH, SET_PDOS. Every other opcode is Not Supported.

**PPM_RESET.** Always valid. Resets the command layer only: command state, notification mask, CC operation mode back to the configured one (on CC at once while Unattached or Disabled, as for SET_CCOM), accept DR_Swap and PR_Swap back to true, the sink path back on through the product hook, the product's own PDO lists back in place of any SET_PDOS replaced, a half-received SET_PDOS series dropped, Error Information 0, MESSAGE_IN/OUT zeroed, the SET_POWER_LEVEL cut lifted, a swap or renegotiation the OPM had parked dropped quietly, and so is a Request of the OPM's waiting out a partner's Wait, or one still unanswered that a Wait later answers (one the engine made on its own goes again; an Accept to the OPM's unanswered Request still makes the contract). Answers Reset Completed alone. It does not touch Type-C or PD state otherwise: an attached partner stays attached, a contract stays in force. The one exception is a list the reset changed back, the cut counted: as with SET_PDOS, a partner in a contract is told at once (a source re-advertises, a sink picks again), with a failure to tell it ignored. `usb_pd_reset` does all of this and also tears the session down as a detach would (detach notification, VBUS off if we sourced, sink path restored) before re-initialising the PHY, Type-C and PD state.

**CANCEL.** Nothing runs long enough to cancel, so it always arrives after the command it meant to stop has finished. Answered anyway with Command Completed and Cancel Completed, because the Linux driver blocks on the completion of the CANCEL itself.

**CONNECTOR_RESET.** Data Reset answers Not Supported: it is for USB4 ports. Hard Reset is Type-C ErrorRecovery, not a PD Hard Reset: CC opens, the partner detaches, the session is rebuilt from Unattached. Not attached: completes with nothing done. Attached as a sink without other power: Dead Battery, nothing done, as opening CC would cut the VBUS we run on. Otherwise the teardown runs inside the command, raising the detach notification, and Completed means started: the re-attach follows as a second Connect Change.

**SET_NOTIFICATION_ENABLE.** Stores the 17-bit mask. Bit 0 gates the interrupt after a command, bits 1..15 the interrupt for connector changes (§4). Bit 16 is stored and never used.

**GET_CAPABILITY.** bmAttributes comes from the product's `UcsiPpmConfig` flags: USB PD, Type-C Current and Power Source VBUS on the device. The rest are library constants: one connector, no alternate modes, bcdBCVersion 0, bcdPDVersion 0x0300, bcdUSBTypeCVersion 0x0200. bmOptionalFeatures carries the SET_POWER_LEVEL bit, which the spec requires set, and otherwise the product's flags: on the device SET_CCOM, PDO Details (GET_PDOS), Cable Details (GET_CABLE_PROPERTY), PD Reset Notification and Negotiated Power Level Change, the ones implemented. The Linux driver honours the bits: it sends GET_PDOS and GET_CABLE_PROPERTY only for them, and the partner's PDOs reach its power supply sysfs through GET_PDOS.

**GET_CONNECTOR_CAPABILITY.** From the configured CC operation mode, not the one SET_CCOM may have changed. The product configures DRP: Operation Mode DRP, USB 2.0 and USB 3.x, Provider, Consumer, all four Swap bits. Partner PD Revision is the revision the contract runs at, coded as in the PD header (1 for 2.0, 2 for 3.0), 0 without a contract; the Linux driver re-reads the command after a connector change for it. Everything else is 0.

**SET_CCOM.** An empty mode set is Invalid Command Parameters. Of the modes offered the most capable wins: DRP, Rp only, Rd only, Disabled; Disabled is refused unless `supports_disabled_state` is configured. The new mode is presented on CC from the next time Type-C starts detection: at once when the port is Unattached (the running toggle is restarted) or Disabled, and after the detach when a partner is attached.

**SET_UOR.** Both Initiate bits together is Invalid Command Parameters. Accept Swaps is stored whenever the command is valid, contract or not, and decides whether a partner's DR_Swap gets Accept or Reject. An Initiate bit asks for a DR_Swap: already in that role completes with nothing sent, contract or not; no contract is PPM Policy Conflict; otherwise the swap is sent or parked (§5). An accepted swap shows as Partner Changed, a refused one as Error with Partner Rejected Swap (§4).

**SET_PDR.** All zero or both Initiate bits is Invalid Command Parameters. Accept Swaps is stored and decides the answer to a partner's PR_Swap. Initiate Source as a sink without other power (`has_alt_power`, integration.md §6) is Dead Battery, as for CONNECTOR_RESET. Already in the role asked for completes with nothing sent, contract or not, as for SET_UOR; otherwise Initiate Source needs a contract as a sink, Initiate Sink one as a source, else PPM Policy Conflict. Sent or parked as for SET_UOR; a parked Initiate Source asks `has_alt_power` again when it is about to go out and, without other power, is dropped and reported as Error with Dead Battery (§4). An accepted swap shows as Power Direction Changed, a refused one as Error with Partner Rejected Swap (§4).

**GET_CURRENT_CAM.** Answers 0xFF, not in any alternate mode. Not Supported would be correct too, but the Linux driver sends this after partner changes when it has alternate modes registered for the partner, and logs an error on refusal; with no alternate modes in the library 0xFF is the truth.

**GET_PDOS.** Our own PDOs come from `config.source_caps`/`sink_caps` as they stand, including a list replaced by SET_PDOS, and not the list SET_POWER_LEVEL trimmed: that cut lives in the policy engine. Partner PDOs are what the policy engine asked the partner for after the contract (policy-engine.md §5): its Sink PDOs in either role, its Source PDOs as a source; as a sink the partner's Source PDOs are the last Source_Capabilities it advertised. A list the partner has not answered yet, or refused, or that a sink-only partner does not have, comes back empty, Data Length 0, as the Linux driver expects of a partner without it. Without a contract and without an advertisement there is no PD partner to report, and that is CC Communication Error. Offset plus count above 7 is Invalid Command Parameters; within range, the answer holds the PDOs there are from the offset, none past the end, and Data Length is 4 times their number: the OPM counts them by it, and the Linux driver asks for the next four whenever four came back. Source Capabilities Type and Range are ignored.

**GET_CABLE_PROPERTY.** Without an attached partner Invalid Command Parameters. The stack never talks to the cable plug (no SOP'), so it reports the floor Type-C guarantees for a cable without an e-marker: 480 Mb/s, 3 A, VBUS in cable, passive, Type-C plug at the far end, latency unknown.

**GET_CONNECTOR_STATUS.** Fields actually filled:

| Field                          | Value                                                                                  |
|--------------------------------|----------------------------------------------------------------------------------------|
| Connector Status Change        | the accumulated bitmap (§4), cleared by this read                                      |
| Power Operation Mode           | attached: PD with a contract, else the Type-C Current the port runs at, the partner's Rp as a sink and ours as a source: USB default, 1.5 A or 3 A |
| Connect Status                 | 1 in AttachedSrc or AttachedSnk                                                        |
| Power Direction                | 1 when we source                                                                       |
| Connector Partner Flags        | USB once attached, nothing else                                                        |
| Connector Partner Type         | UFP attached when we are DFP, DFP attached when we are UFP; follows DR_Swap            |
| Request Data Object            | the contract's RDO, only with a contract                                               |
| bcdPDVersion Operation Mode    | the PD revision negotiated with the partner, only with a contract                      |
| Orientation                    | 1 when CC2 is the active line                                                          |
| Sink Path Status               | 1 while sinking and SET_SINK_PATH has not switched the path off                        |
| everything else                | 0                                                                                      |

**SET_POWER_LEVEL.** The Source/Sink bit of the command says which side it is about. As a source: needs a contract as source, else Invalid Command Parameters. Max Power and Operating Current cap the advertised Fixed PDOs, a zero meaning no cap in that dimension: a PDO's current is clamped to Operating Current rounded down to the step our supply sets its limit in (`source_current_step_ma`, 40 mA on the device), a PDO whose power still exceeds Max Power is dropped, so an all-zero command restores the full list. A cap that drops the first (5 V) PDO, leaves no current a step can reach, or leaves a list the product's `pdos_accept` refuses, is PPM Policy Conflict with nothing changed; a cap that changes nothing completes without re-advertising; otherwise Source_Capabilities are re-sent and the OPM sees Negotiated Power Level Change with the new contract, or Error with Contract Negotiation Failure if the partner's Request is refused. Type-C Current is logged and not applied: with a PD contract Rp carries the SinkTxOk/SinkTxNG signal, not a current limit. As a sink: needs a contract as sink; Operating Current 0 re-requests the contract PDO at the most we may draw, any other value requests that current, one under the product's minimum (`config.sink_min_current_ma`) being PPM Policy Conflict with no Request sent; either is clamped to the PDO's maximum and to the current our own sink list holds at that voltage, as the first Request was, and a voltage our sink list no longer holds is PPM Policy Conflict. Sent or parked (§5); a refused Request is Error with Contract Negotiation Failure (§4). The caps belong to the session: they are forgotten at attach and detach, when SET_PDOS replaces the source list and at PPM_RESET.

**SET_SINK_PATH.** Without a `sink_path_set` hook in the config the command is Not Supported, and the product configures none: the power service has no input-disable call yet. With one: rejected (Set Sink Path Rejected) unless attached as a sink, when disabling without other power, or when the hook refuses; a request for the state already in force completes without calling the hook. Detach and PPM_RESET switch the path back on through the hook, with no notification; init starts with it on.

**SET_PDOS.** Replaces our own source or sink list, possibly over several commands: Data Index 0 opens a series and carries Number of PDOs (1..7), each chunk appends the PDOs MESSAGE_OUT holds, End of Message closes it. Data Index counts chunks: each chunk must carry the index after the previous one's. While the series is open, a retry of the last chunk, same index, is accepted and replaces it, as the spec allows. A chunk with any other index, with the other Source/Sink bit, overflowing the count, or with a Data Length not a multiple of 4 is Invalid Command Parameters and drops the series. On End of Message the list must be complete and Fixed Supply only, every PDO with a current above zero, with 5 V first, the shape PDO selection and RDO building assume and the vSafe5V contract every session starts from, voltages strictly ascending (PD R3.2 §6.4.1: a position names its voltage only then; a list out of order is refused, not sorted, since the host and the partner address PDOs by position), and a source list's voltages told apart by the comparator (type-c.md §9), else Invalid Command Parameters; a source current off `source_current_step_ma` is PPM Policy Conflict, our supply could not set it; a sink current under the product's minimum (`config.sink_min_current_ma`) is PPM Policy Conflict too; then the product's `pdos_accept` hook may refuse it with PPM Policy Conflict. The product refuses PDOs below 5 V, source PDOs above 9 V or 20 W, below 120 mA, the charger's OTG floor, sink PDOs above 20 V or 25 W, and anything above 3 A. The list is then stored and the policy engine told: a new source list clears the SET_POWER_LEVEL caps and re-advertises if a source contract is in force; a new sink list re-runs PDO selection against the stored offer if a sink contract is in force and sends a new Request only when the chosen RDO or the voltage at its position differs. The list lives until PPM_RESET or `usb_pd_reset` restores the product's own.

## 8. Deliberately not implemented

- Asynchronous commands, Busy, a real CANCEL.
- Alternate modes and the VDM discovery behind them; GET_CURRENT_CAM answers "none".
- Cable discovery (SOP'); GET_CABLE_PROPERTY reports the no-e-marker floor.
- READ_POWER_LEVEL, GET_PD_MESSAGE, GET_ATTENTION_VDO, SET_USB, GET_LPM_PPM_INFO, CHUNKING_SUPPORT, SET_RETIMER_MODE, firmware update and security commands.
- Battery Charging Status, the External Supply and Battery Charging notifications.
- More than one connector.
