# Flat project XDC: no Tcl procedures or conditionals (Vivado ignores those).
# Only first-stage D pins are selected. Stage two and downstream logic remain
# normally timed. Bound CDC latency and bus skew to 4 ns, the faster clock's
# period (RX up to 250 MHz). Only actual connected register-to-D paths apply.
set pps_sources [get_cells -quiet -hier -filter {NAME =~ *pps_counter_0/inst/*_reg* && IS_SEQUENTIAL == 1}]

# Each direction is one bus held still in its source domain by the handshake in
# pps_counter.v. Bound routing and skew into the capturing registers.

# RX -> AXI: status snapshot and acknowledge.
set pps_to_axi [get_cells -quiet -hier -filter {NAME =~ *pps_counter_0/inst/status_snap_reg* || NAME =~ *pps_counter_0/inst/ack_sync_reg?0?}]
set pps_to_axi_d [get_pins -of_objects $pps_to_axi -filter {REF_PIN_NAME == D}]
set_max_delay -datapath_only 4.000 -from $pps_sources -to $pps_to_axi_d
set_bus_skew 4.000 -from $pps_sources -to $pps_to_axi_d

# AXI -> RX: configuration bundle, its change pulses and request.
set pps_to_rx [get_cells -quiet -hier -filter {NAME =~ *pps_counter_0/inst/cfg_act_reg* || NAME =~ *pps_counter_0/inst/cnt_clr_reg || NAME =~ *pps_counter_0/inst/cfg_new_reg || NAME =~ *pps_counter_0/inst/req_sync_reg?0?}]
set pps_to_rx_d [get_pins -of_objects $pps_to_rx -filter {REF_PIN_NAME == D}]
set_max_delay -datapath_only 4.000 -from $pps_sources -to $pps_to_rx_d
set_bus_skew 4.000 -from $pps_sources -to $pps_to_rx_d

# External PPS: asynchronous input to only the first synchronization stage.
set pps_first [get_cells -quiet -hier -filter {NAME =~ *pps_counter_0/inst/pps_meta_reg?0?}]
set_false_path -to [get_pins -of_objects $pps_first -filter {REF_PIN_NAME == D}]

# Reset arrives from the AXI domain into the first synchronizer stage only; the
# second stage and the whole reset fanout remain timed against the RX clock.
set pps_reset_first [get_cells -quiet -hier -filter {NAME =~ *pps_counter_0/inst/cnt_reset_sync_reg?0?}]
set_false_path -to [get_pins -of_objects $pps_reset_first -filter {REF_PIN_NAME == D || REF_PIN_NAME == R || REF_PIN_NAME == S}]
