# Known issues

Where the code of `lib/usb` differs from the documents in this directory. The documents describe the intended behaviour; an entry here is a defect to fix, and goes away with the fix. Each entry names the document section it contradicts and the code that does it.

## ucsi-commands.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §7 PPM_RESET, SET_SINK_PATH | PPM_RESET switches the sink path back on through the product hook | sets the `sink_path_enabled` flag only; `sink_path_set` is not called, and since the flag now reads "on", the restore at the next detach returns early too, so with a hook the hardware path stays off across detaches while GET_CONNECTOR_STATUS reports Sink Path Status 1. `usb_pd_reset` goes through the same function. Latent: the product configures no hook | `ucsi_ppm_cmd_reset_state`, `ucsi_ppm_cmd_sink_path_restore` in `src/ucsi_ppm_cmd.c` |
| §7 PPM_RESET, SET_PDOS | PPM_RESET and `usb_pd_reset` put the product's PDO lists back and drop a half-received SET_PDOS series | SET_PDOS overwrites `config.source_caps`/`sink_caps` in place and nothing restores them until reboot; `set_pdos_next_index` and the stage survive PPM_RESET | `handle_set_pdos`, `ucsi_ppm_cmd_reset_state` in `src/ucsi_ppm_cmd.c`; `ucsi_ppm_reset` in `src/ucsi_ppm.c` |
| §7 PPM_RESET | `usb_pd_reset` tears the session down as a detach would before re-initialising | `ucsi_ppm_tc_reset` is `ucsi_ppm_tc_init` and skips `tc_teardown_session`: with a partner attached there is no detach notification, VBUS stays driven if we sourced, the sink path is not restored, the Connector Status Change bitmap is not cleared | `ucsi_ppm_reset` in `src/ucsi_ppm.c`, `ucsi_ppm_tc_reset` in `src/ucsi_ppm_tc.c` |
| §5, §4 | every loss of a parked AMS stores CC Communication Error and raises the Error connector change | only the SinkTxOk timeout does. A Hard Reset or Soft_Reset drops the parked AMS with a log line, a detach drops it silently through `ucsi_ppm_pe_init`, and a replay whose preconditions are gone is only logged | `pe_restart_after_hard_reset`, `pe_run_deferred_ams`, `ucsi_ppm_pe_on_detach` in `src/ucsi_ppm_pe.c` |
| §7 SET_CCOM | the new mode is presented at once when the port is Unattached or Disabled | `current_cc_operation_mode` is read only when detection (re)starts: after a teardown, a failed AttachWait or ErrorRecovery. While Unattached the running toggle keeps the old mode, so after SET_CCOM Rd-only the next partner can still attach with us as source; from Disabled nothing short of `usb_pd_reset` leaves it (latent, the product has no `supports_disabled_state`) | `handle_set_ccom` in `src/ucsi_ppm_cmd.c`; `tc_start_detection`, `tc_apply_phy_config` in `src/ucsi_ppm_tc.c` |
| §7 SET_UOR | Initiate toward the role already held completes with nothing sent, contract or not | the contract check comes first, so without a contract it fails with PPM Policy Conflict | `ucsi_ppm_pe_request_dr_swap` in `src/ucsi_ppm_pe.c` |
| §7 SET_PDOS | a retry of the last chunk with the same Data Index is accepted | any index other than the next expected one, the same index included, fails with Invalid Command Parameters and drops the series | `handle_set_pdos` in `src/ucsi_ppm_cmd.c` |
| §7 GET_CONNECTOR_STATUS | bcdPDVersion Operation Mode is the PD revision negotiated with the partner | the constant `UCSI_PPM_VERSION_PD` (0x0300), also with an R2.0 partner. The negotiated revision is `prl_our_spec_rev`, a 2-bit Specification Revision code, so the fix needs a conversion to BCD | `handle_get_connector_status` in `src/ucsi_ppm_cmd.c` |
| §3 | PPM Policy Conflict is for policy refusals | SET_UOR, SET_PDR and SET_POWER_LEVEL as a sink turn every non-Ok policy engine status into PPM Policy Conflict, a `UcsiPpmStatusHalError` included. Latent: the protocol layer always queues a message, so that status is never returned; the mapping is only wrong on paper | `handle_set_uor`, `handle_set_pdr`, `handle_set_power_level` in `src/ucsi_ppm_cmd.c` |
| Terms, §2, §5, §7 | a contract lasts until a detach, Hard Reset or PR_Swap ends it; a command that needs it while an AMS is in flight is parked | "contract" is checked as "PE in SnkReady/SrcReady", so while a swap or re-advertise is in flight GET_CONNECTOR_STATUS reports USB Default without RDO or bcdPDVersion, SET_UOR/SET_PDR fail with PPM Policy Conflict, SET_POWER_LEVEL with Invalid Command Parameters, and SET_PDOS stores its list without re-advertising or re-requesting and still completes | `handle_get_connector_status`, `handle_set_power_level` in `src/ucsi_ppm_cmd.c`; `pe_in_ready`, `ucsi_ppm_pe_request_*`, `ucsi_ppm_pe_src_caps_changed`, `ucsi_ppm_pe_snk_caps_changed` in `src/ucsi_ppm_pe.c` |
| §2, §3, §4, §7 | a partner's Reject, Wait or Not_Supported to a swap or Request the OPM started raises Error with Partner Rejected Swap or Contract Negotiation Failure | nothing is raised or stored; the swap states and SnkWaitForAccept just return to Ready, and the Linux driver gives up on its own 5 s timeout | `pe_handle_control_message` in `src/ucsi_ppm_pe.c` (WaitForDrSwapResponse, PrSwapSnkSendSwap, PrSwapSrcSendSwap, SnkWaitForAccept) |
| §3, §4 | a Hard Reset is reported as PD Reset Complete, with Error and the Hard Reset bit when it ended an AMS the OPM started | neither is raised; `UCSI_PPM_CSC_PD_RESET_COMPLETE` and `UCSI_PPM_ERR_HARD_RESET` are defined and never used | `pe_restart_after_hard_reset` in `src/ucsi_ppm_pe.c` |

## type-c.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §3 | the negotiated current is the sink's limit while a contract exists, AMS in flight or not | the contract is used only while the policy engine is in SnkReady; during any AMS inside a contract (a renegotiation, a swap) the limit falls back to the Rp reading with the TypeC tag, and inside a contract that Rp is SinkTxOk/NG, 3 A or 1.5 A, not an allowance | `ucsi_ppm_tc_update_sink_current_limit` in `src/ucsi_ppm_tc.c` |
| §2.5, §6, §9 | the auto-GoodCRC header carries the policy engine's data role, which a Hard Reset puts back at the default | the attach and rebuild paths write the data role equal to the power role, and `pe_restart_after_hard_reset` does not reset `pe_data_role_is_dfp`. After a DR_Swap the chip's GoodCRC header and the frames the policy engine builds disagree on the data role, after a Hard Reset the policy engine keeps the swapped role, and a rebuild after a failed configuration write (§9) puts the pre-swap role into the chip | `tc_apply_attached_pd_config` in `src/ucsi_ppm_tc.c`; `pe_restart_after_hard_reset` in `src/ucsi_ppm_pe.c` |
| §1 | a CC operation mode set while Unattached or Disabled restarts detection at once | listed under ucsi-commands.md §7 SET_CCOM | |

## policy-engine.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §3 | an acknowledged advertisement starts SenderResponse, and a Request that does not come is a Hard Reset | no SenderResponse runs in SrcSendCapabilities: every advertisement is repeated 150 ms later whether or not it was acknowledged, nCapsCount times, then the partner is Type-C only. A sink whose PD engine is wedged is never reset | `ucsi_ppm_pe_tick`, `ucsi_ppm_pe_on_tx_retried` in `src/ucsi_ppm_pe.c` |
| §7 | a source Hard Reset cycles VBUS and VCONN and advertises after tSrcRecover | the engine re-advertises at once on the VBUS that is already up; VBUS and VCONN are not touched | `pe_restart_after_hard_reset` in `src/ucsi_ppm_pe.c` |
| §2, §3 | withdrawing the Type-C-only conclusion starts the wait for capabilities, or the advertising, afresh | only the flag and the Hard Reset counter are cleared. A sink's SinkWaitCap is left expired, so the next tick Hard Resets unless the message was Source_Capabilities; a source's nCapsCount is left exhausted, so the next tick concludes Type-C only again without advertising | `ucsi_ppm_pe_handle_message`, `ucsi_ppm_pe_tick` in `src/ucsi_ppm_pe.c` |
| §3 | a Request asking more current than the PDO offers is Rejected | only the object position is checked; the current fields are not read, and the supply is set to the PDO's current | `pe_src_handle_request` in `src/ucsi_ppm_pe.c` |
| §7 | retries exhausted during any step of a PR_Swap go to Hard Reset | a transmit failure in any PR_Swap state is ignored; only the state's timer, counted from the queueing, eventually Hard Resets | `ucsi_ppm_pe_handle_phy_event`, TxRetryFail `default` branch in `src/ucsi_ppm_pe.c` |
| §4 Get_Status | "powered from the partner" while a sink contract exists | reported only in SnkReady; during an AMS inside the contract the answer is "battery" | `pe_send_status` in `src/ucsi_ppm_pe.c` |

## protocol.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §3 | a verdict and a collision in one burst: the verdict is taken first, the collision is then a GoodCRC's | the pump emits the collision (INTERRUPT) before transmit success (INTERRUPTA), so the acknowledged frame is parked, re-sent as a duplicate and the policy engine's timer re-armed for it | `ucsi_ppm_phy_pump` in `src/ucsi_ppm_phy.c`, `ucsi_ppm_prl_handle_phy_event` in `src/ucsi_ppm_prl.c` |
| §4 | the staged GoodCRC is staged again after a role change | it is matched on MessageID alone; a role change with no transmit in between leaves the staged frame with the old role bits | `prl_stage_goodcrc` in `src/ucsi_ppm_prl.c` |
| §6 | the collision count belongs to the frame | it is cleared only by a real verdict with no retry parked; a retry presumed sent by the drain or the 15 ms wait leaves its count to the next frame | `prl_drain_rx_fifo`, `prl_frame_in_flight`, `ucsi_ppm_prl_handle_phy_event` in `src/ucsi_ppm_prl.c` |
| §7 | verdicts from before a Hard Reset are not delivered | a transmit failure in the same burst as the Hard Reset reaches the policy engine after its restart; in SrcSendCapabilities it re-arms the advertisement timer | `ucsi_ppm_phy_pump` in `src/ucsi_ppm_phy.c`, `ucsi_ppm_pe_handle_phy_event` in `src/ucsi_ppm_pe.c` |
| §7 | our Soft_Reset waits out a software GoodCRC on the wire | `ucsi_ppm_prl_reset`, which the policy engine calls before queueing the Soft_Reset, clears the GoodCRC-on-wire guard, so the Soft_Reset may be written over it | `ucsi_ppm_prl_reset` in `src/ucsi_ppm_prl.c`, `pe_request_soft_reset` in `src/ucsi_ppm_pe.c` |

## integration.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §6 `has_alt_power` | any read failure counts as no battery | a failed battery-status read is taken as "not fully discharged", and the answer can still be yes | `pd_alt_power_refresh` in `applications/services/pd/pd.c` |
| §6 `sink_current_limit_set` | the latest value is applied, never dropped | the message is put into an 8-slot queue without waiting; a full queue drops it with a log line, and the core, being change-gated, never repeats it. Same for the input voltage threshold | `pd_sink_current_limit_set`, `pd_apply_contract_vindpm` in `applications/services/pd/pd.c` |
| §2 | the two notifications are safe from any context | `pending_flags` is a plain read-modify-write in the notifications and in the tick, so a flag set between the tick's load and store is lost. Latent: nothing calls them from an interrupt today | `ucsi_ppm_notify_fusb302_irq`, `ucsi_ppm_notify_power_supply_ready`, `ucsi_ppm_tick` in `src/ucsi_ppm.c` |
| §5 | the doorbell copy is taken under the image lock | under the firmware's critical section: right on the device, where that masks the intercom's writer, wrong for a transport whose writer runs above it | `usb_pd_worker_ucsi_control` in `lib/usb_v2/src/usb_pd.c` |

