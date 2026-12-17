# Known issues

Where the code of `lib/usb` differs from the documents in this directory. The documents describe the intended behaviour; an entry here is a defect to fix, and goes away with the fix. Each entry names the document section it contradicts and the code that does it.

## policy-engine.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §7 | a Soft_Reset keeps the roles | the restart after a Soft_Reset, ours accepted or the partner's, puts the data role back at the default for the power role, undoing a DR_Swap, and without rewriting the chip's GoodCRC header bits, which keep the swapped role | `pe_restart_after_reset` in `src/ucsi_ppm_pe.c` |

## type-c.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §1 | Disabled: terminations open, no toggle; a SET_CCOM made while Unattached restarts detection at once | SET_CCOM to Disabled while Unattached opens the terminations but leaves CONTROL2.TOGGLE running from the previous mode, so the chip keeps presenting Rp or Rd. The unit test for it asserts on a mock register that was zeroed just before | `tc_start_detection` in `src/ucsi_ppm_tc.c`, `test_cmd_set_ccom_with_nobody_attached_takes_effect_now` in `src/ucsi_ppm_test.c` |
| §6 | a Hard Reset does not change the Type-C state | as a source the SrcRecover polls leave the comparator on VBUS (protocol.md §2 below) and `handle_comp_changed` is not gated for that state, so the comparator edge the poll causes, or VBUS coming back, tears the session down as "src detach: comp above mdac" | `ucsi_ppm_pe_tick` SrcRecover in `src/ucsi_ppm_pe.c`, `handle_comp_changed` in `src/ucsi_ppm_tc.c` |
| §9 | every configuration write goes through `tc_phy` | the toggle restart after an undecodable toggle result is written directly; if it fails nothing is marked pending and Unattached has no timer, so the port sits without a toggle | `handle_toggle_done` in `src/ucsi_ppm_tc.c` |

## protocol.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §2 | the policy engine gives the comparator back to the CC detach threshold after each look at VBUS | only the PS_RDY check (`ucsi_ppm_tc_src_vbus_at`) restores MEASURE; the vSafe0V polls of a PR_Swap and of SrcRecover leave it on VBUS at 840 mV, so the CC detach of type-c.md §4 is gone until the next Rp write or chip rebuild | `ucsi_ppm_pe_tick` PrSwapSrcTransitionToOff and SrcRecover in `src/ucsi_ppm_pe.c`, `ucsi_ppm_phy_measure_vbus_threshold` in `src/ucsi_ppm_phy.c` |
| §5 | the FIFO is flushed before every write | the staging write flushes only when a GoodCRC is believed staged; after a verdict presumed lost nothing flushes what the chip may still hold before the next GoodCRC is staged | `ucsi_ppm_phy_stage_goodcrc` in `src/ucsi_ppm_phy.c` |

## ucsi-commands.md

| Section | Document says | Code does | Where |
|---|---|---|---|
| §2 | a partner's Not_Supported to a Request the OPM started is Error with Contract Negotiation Failure | in SnkWaitForAccept only Accept, Reject and Wait are handled; Not_Supported is ignored, SenderResponse expires into a Hard Reset, reported as PD Reset Complete and Error with the Hard Reset bit | `ucsi_ppm_pe_handle_message` SnkWaitForAccept in `src/ucsi_ppm_pe.c` |
| §7 PPM_RESET | the CC operation mode goes back to the configured one | only the stored value does; while Unattached or Disabled the toggle keeps the mode the last SET_CCOM put on CC until detection next restarts, unlike SET_CCOM itself | `ucsi_ppm_cmd_reset_state`, `handle_ppm_reset` in `src/ucsi_ppm_cmd.c` |
