# Q3_SWEEP_API=1
# Vivado 2022.2, existing working Ultra96 project (preserves PS board setup).
# vivado -mode batch -source run_vivado.tcl -tclargs /path/design.xpr
# Optional positional arguments: HLS_IP_DIRECTORY OUTPUT_DIRECTORY CLOCK_MHZ JOBS
# Defaults: build/gemv_q236/solution1/impl/ip, timestamped impl-q6 directory,
#           200 MHz accelerator from 100 MHz PL0 via MMCM, 8 jobs. Does not program the board or change boot files.

proc one {objects description} {
    if {[llength $objects] != 1} {error "Expected one $description, found: $objects"}
    return [lindex $objects 0]
}
proc connected_net {pin} {
    return [one [get_bd_nets -quiet -of_objects [get_bd_pins $pin]] "net on $pin"]
}
proc require_same_clock {pin clock_net} {
    if {[connected_net $pin] ne $clock_net} {
        error "$pin must use the accelerator clock for this script's single-clock design"
    }
}
proc bytes_value {value} {
    if {[regexp -nocase {^([0-9]+)([KMG])$} $value -> n unit]} {
        set shift [dict get {K 10 M 20 G 30} [string toupper $unit]]
        return [expr {wide($n) << $shift}]
    }
    return [expr {wide($value)}]
}
proc finished {run} {
    set status [get_property STATUS [get_runs $run]]
    if {[get_property PROGRESS [get_runs $run]] ne "100%" ||
        [regexp -nocase {error|failed} $status]} {
        error "$run did not finish successfully: $status. Inspect its runme.log."
    }
}
proc routed_pulse_slack {report} {
    # Vivado 2022.2 does not expose STATS.WPWS on every implementation run.
    # Read the design-wide summary table, not a particular clock/path group.
    set f [open $report r]
    set text [read $f]
    close $f
    set in_summary 0
    set have_header 0
    foreach line [split $text "\n"] {
        if {[string match {*Design Timing Summary*} $line]} {set in_summary 1}
        if {!$in_summary} {continue}
        if {[regexp {WNS\(ns\).*WHS\(ns\).*WPWS\(ns\)} $line]} {
            set have_header 1
            continue
        }
        if {!$have_header} {continue}
        set row [regexp -all -inline {\S+} $line]
        if {![llength $row] || [regexp {^[[:space:]-]+$} $line]} {continue}
        if {[llength $row] != 12} {error "Unexpected design timing summary row in $report: $line"}
        foreach value $row {
            if {![string is double -strict $value]} {error "Non-numeric design timing summary in $report: $line"}
        }
        # WNS,TNS,setup failing/total,WHS,THS,hold failing/total,WPWS,...
        return [lindex $row 8]
    }
    error "Missing design-wide pulse-width slack in $report; no export permitted"
}
proc choose_pl0_dividers {source_mhz requested_mhz} {
    set best_error Inf
    set best {}
    # Prefer divisor1=1 when equivalent products exist.
    for {set d1 1} {$d1 <= 63} {incr d1} {
        for {set d0 1} {$d0 <= 63} {incr d0} {
            set rate [expr {$source_mhz / double($d0*$d1)}]
            set error [expr {abs($rate-$requested_mhz)}]
            if {$error < $best_error} {
                set best_error $error
                set best [list $d0 $d1 $rate]
            }
        }
    }
    if {$best_error > 0.02*$requested_mhz} {
        error "PL0 source $source_mhz MHz cannot meet $requested_mhz MHz within 2%; closest is [lindex $best 2] MHz"
    }
    return $best
}

if {$argc < 1 || $argc > 5} {
    error "Usage: -tclargs PROJECT.xpr ?HLS_IP_DIR? ?OUTPUT_DIR? ?CLOCK_MHZ? ?JOBS?"
}
set here [file dirname [file normalize [info script]]]
set project_file [file normalize [lindex $argv 0]]
set ip_dir [file join $here build/gemv_q236/solution1/impl/ip]
set out [file join $here impl-q6 [clock format [clock seconds] -format %Y%m%d-%H%M%S]]
set mhz 200
set jobs 8
if {$argc > 1} {set ip_dir [file normalize [lindex $argv 1]]}
if {$argc > 2} {set out [file normalize [lindex $argv 2]]}
if {$argc > 3} {set mhz [lindex $argv 3]}
if {$argc > 4} {set jobs [lindex $argv 4]}
if {![string is double -strict $mhz] || $mhz <= 0 || $mhz > 250} {
    error "CLOCK_MHZ must be in (0,250]"
}
if {![string is integer -strict $jobs] || $jobs < 1} {error "JOBS must be a positive integer"}
if {![file isfile $project_file]} {error "Missing project: $project_file"}
if {[auto_execok unzip] eq ""} {error "unzip is required to extract the matching HWH from the XSA"}
if {![file isfile [file join $ip_dir component.xml]]} {
    error "Missing exported IP in $ip_dir; run run_hls.tcl first"
}
if {[file exists $out]} {error "Output directory already exists; choose a new directory: $out"}
set hw_header [one [glob -nocomplain -directory $ip_dir drivers/*/src/xgemv_q2k_u96_hw.h] "HLS register header"]
file mkdir [file join $out reports]
set reports [file join $out reports]
open_project $project_file

# Retain other custom repositories; put this export first. Version 1.2 avoids
# accidentally selecting a stale Q2/Q3-only version 1.0 in an older repository.
set repos [get_property ip_repo_paths [current_project]]
set ordered_repos [list $ip_dir]
foreach repo $repos {
    if {[file normalize $repo] ne [file normalize $ip_dir]} {lappend ordered_repos $repo}
}
set_property ip_repo_paths $ordered_repos [current_project]
update_ip_catalog -rebuild
set ip_version 1.2
if {[info exists ::env(Q3_IP_VERSION)]} {set ip_version $::env(Q3_IP_VERSION)}
set vlnv xilinx.com:hls:gemv_q2k_u96:$ip_version
one [get_ipdefs -all -quiet $vlnv] "Q6 HLS IP ($vlnv); rerun the updated run_hls.tcl if missing"
set bd_file [one [get_files -quiet */Ultra96_Design.bd] "Ultra96_Design.bd"]
# Keep plain names/paths across upgrade_ip: it reloads the BD and invalidates
# Vivado object handles (even Tcl variables holding those handles become null).
set bd_path [file normalize $bd_file]
open_bd_design $bd_file
set ip /gemv_q2k_u96_0
set ps /zynq_ultra_ps_e_0
one [get_bd_cells -quiet $ip] "gemv_q2k_u96_0"
one [get_bd_cells -quiet $ps] "ZynqMP PS"
write_bd_tcl -force [file join $reports before-upgrade.bd.tcl]
set previous_vlnv [get_property VLNV [get_bd_cells $ip]]
puts "Selecting HLS IP: $previous_vlnv -> $vlnv"
upgrade_ip -vlnv $vlnv [get_bd_cells $ip]
# Reopen/select the upgraded BD and resolve fresh objects, including the file.
set bd_file [one [get_files -quiet $bd_path] "upgraded Ultra96_Design.bd"]
open_bd_design $bd_file
one [get_bd_cells -quiet $ip] "upgraded gemv_q2k_u96_0"
one [get_bd_cells -quiet $ps] "ZynqMP PS after upgrade"
if {[get_property VLNV [get_bd_cells $ip]] ne $vlnv} {
    error "HLS IP upgrade did not select $vlnv (previously $previous_vlnv). For preserved older RTL, use reexport_ip.tcl with a version newer than the BD, then set Q3_IP_VERSION to that version."
}
report_ip_status -file [file join $reports ip-status.rpt]

# This project's PS preset retains explicit divisors and ACT_FREQMHZ. Changing
# only FREQMHZ leaves both the real divisors and propagated clock at 100 MHz.
# Derive the existing source rate from the actual clock and current divisors;
# do not retune a shared PLL or switch the whole PS clock wizard mode.
set clkcfg CONFIG.PSU__CRL_APB__PL0_REF_CTRL
set old_actual [get_property ${clkcfg}__ACT_FREQMHZ [get_bd_cells $ps]]
set old_d0 [get_property ${clkcfg}__DIVISOR0 [get_bd_cells $ps]]
set old_d1 [get_property ${clkcfg}__DIVISOR1 [get_bd_cells $ps]]
set old_source [get_property ${clkcfg}__SRCSEL [get_bd_cells $ps]]
if {![string is double -strict $old_actual] || $old_actual <= 0 ||
    ![string is integer -strict $old_d0] || $old_d0 < 1 || $old_d0 > 63 ||
    ![string is integer -strict $old_d1] || $old_d1 < 1 || $old_d1 > 63} {
    error "Invalid existing PL0 clock: actual=$old_actual divisors=$old_d0,$old_d1"
}
set source_mhz [expr {$old_actual*$old_d0*$old_d1}]
set reference_mhz 100
lassign [choose_pl0_dividers $source_mhz $reference_mhz] new_d0 new_d1 selected_mhz
puts "PL0: $old_source source approximately $source_mhz MHz; divisors $old_d0/$old_d1 -> $new_d0/$new_d1"
# ACT_FREQMHZ is the PS wizard's cached derived value; keep it consistent with
# the programmed divisors, rather than changing only clock-pin metadata.
set_property -dict [list \
    ${clkcfg}__FREQMHZ $reference_mhz \
    ${clkcfg}__DIVISOR0 $new_d0 \
    ${clkcfg}__DIVISOR1 $new_d1 \
    ${clkcfg}__ACT_FREQMHZ [format %.6f $selected_mhz]] [get_bd_cells $ps]
# Use an MMCM so the existing 1.5 GHz PLL need not change to reach 200 MHz.
# Move every sink on the original PL0 net, including AXI and reset clocks.
set ref_net [connected_net $ps/pl_clk0]
set wiz /q3_clk_wiz
if {![llength [get_bd_cells -quiet $wiz]]} {
    create_bd_cell -type ip -vlnv xilinx.com:ip:clk_wiz:6.0 $wiz
}
# Configure and repair connections even if a previous run created the wizard
# but stopped before completing the rewiring.
set_property -dict [list CONFIG.PRIM_SOURCE {No_buffer} \
    CONFIG.PRIM_IN_FREQ $selected_mhz CONFIG.CLKOUT1_REQUESTED_OUT_FREQ $mhz \
    CONFIG.USE_LOCKED true CONFIG.USE_RESET true CONFIG.RESET_TYPE ACTIVE_LOW] [get_bd_cells $wiz]
set sink_names {}
foreach sink [get_bd_pins -of_objects [get_bd_nets $ref_net] -filter {DIR == I}] {
    # A BD pin object string is its full hierarchical path. NAME is only the
    # leaf (e.g. maxihpm0_fpd_aclk), which get_bd_pins cannot resolve at root.
    set path [format %s $sink]
    if {$path ne "$wiz/clk_in1"} {lappend sink_names $path}
}
foreach sink $sink_names {
    set pin [one [get_bd_pins -quiet $sink] "clock sink $sink"]
    disconnect_bd_net [get_bd_nets $ref_net] $pin
    connect_bd_net [get_bd_pins $wiz/clk_out1] $pin
}
foreach {driver sink} [list $ps/pl_clk0 $wiz/clk_in1 $ps/pl_resetn0 $wiz/resetn] {
    set expected [connected_net $driver]
    set pin [one [get_bd_pins -quiet $sink] "wizard input $sink"]
    set existing [get_bd_nets -quiet -of_objects $pin]
    if {![llength $existing]} {
        connect_bd_net [get_bd_pins $driver] $pin
    } elseif {[one $existing "net on $sink"] ne $expected} {
        error "$sink is connected to an unexpected net: $existing; expected $expected"
    }
}
require_same_clock $wiz/clk_in1 $ref_net
set pl0 [connected_net $wiz/clk_out1]
require_same_clock $ip/ap_clk $pl0
foreach port {maxihpm0_fpd_aclk maxihpm1_fpd_aclk saxihp0_fpd_aclk saxihp1_fpd_aclk saxihp2_fpd_aclk saxihp3_fpd_aclk} {
    require_same_clock $ps/$port $pl0
}
set reset_count 0
foreach reset [get_bd_cells -hier -filter {VLNV =~ xilinx.com:ip:proc_sys_reset:*}] {
    if {[connected_net $reset/slowest_sync_clk] ne $pl0} {continue}
    incr reset_count
    set lockpin [get_bd_pins $reset/dcm_locked]
    foreach net [get_bd_nets -quiet -of_objects $lockpin] {disconnect_bd_net $net $lockpin}
    connect_bd_net [get_bd_pins $wiz/locked] $lockpin
}
if {!$reset_count} {error "No reset controller clocked by the accelerator clock"}
# The existing design uses HP0 for the page table, HP1/HP2 for weight streams,
# and HP3 for activation/output. Check every master can address low 2 GiB DDR.
foreach bus {m_axi_gmem2 m_axi_gmem0 m_axi_gmem3 m_axi_gmem1} {
    one [get_bd_intf_nets -quiet -of_objects [get_bd_intf_pins $ip/$bus]] "connection on $bus"
    set space [one [get_bd_addr_spaces -quiet $ip/Data_$bus] "address space for $bus"]
    set ddr_ok 0
    foreach seg [get_bd_addr_segs -of_objects $space] {
        if {[string match *DDR_LOW* $seg] &&
            [bytes_value [get_property OFFSET $seg]] == 0 &&
            [bytes_value [get_property RANGE $seg]] >= 0x80000000} {set ddr_ok 1}
    }
    if {!$ddr_ok} {error "$bus needs a low-DDR mapping covering 0x00000000..0x7fffffff"}
}
foreach port {S_AXI_HP0_FPD S_AXI_HP1_FPD S_AXI_HP2_FPD S_AXI_HP3_FPD} {
    set width [get_property CONFIG.DATA_WIDTH [get_bd_intf_pins $ps/$port]]
    if {$width != 128} {error "$port must be configured for 128 bits; got $width"}
}

# Update all existing PS mappings of the accelerator's register segment.
set control_segs [get_bd_addr_segs -quiet $ps/Data/SEG_gemv_q2k_u96_0_Reg*]
if {![llength $control_segs]} {error "Missing PS-to-accelerator control address mapping"}
foreach seg $control_segs {
    set_property offset 0xA0000000 $seg
    set_property range 256K $seg
}
validate_bd_design
save_bd_design
if {[get_property ${clkcfg}__SRCSEL [get_bd_cells $ps]] ne $old_source ||
    [get_property ${clkcfg}__DIVISOR0 [get_bd_cells $ps]] != $new_d0 ||
    [get_property ${clkcfg}__DIVISOR1 [get_bd_cells $ps]] != $new_d1} {
    error "PS validation changed the selected PL0 source/divisors; inspect the clock configuration"
}
set actual_hz [get_property CONFIG.FREQ_HZ [get_bd_pins $ps/pl_clk0]]
puts "Requested PL0 reference: $reference_mhz MHz; BD reports: $actual_hz Hz"
if {$actual_hz <= 0 || abs($actual_hz/1.0e6-$reference_mhz) > 0.02*$reference_mhz} {
    error "Actual PL0 differs by more than 2% from requested clock; inspect PS clock configuration"
}
set accel_hz [get_property CONFIG.FREQ_HZ [get_bd_pins $wiz/clk_out1]]
if {$accel_hz <= 0 || abs($accel_hz/1.0e6-$mhz) > 0.001*$mhz} {
    error "Accelerator clock $accel_hz Hz does not meet requested $mhz MHz"
}
puts "Accelerator clock: $accel_hz Hz (PL0 reference: $actual_hz Hz)"
write_bd_tcl -force [file join $reports upgraded.bd.tcl]
set f [open [file join $reports build-settings.txt] w]
puts $f "Vivado: [version -short]\nProject: $project_file\nIP repo: $ip_dir\nIP: $vlnv\nRequested MHz: $mhz\nBD clock Hz: $actual_hz"
puts $f "Accelerator clock Hz: $accel_hz"
puts $f "PL0 source: $old_source\nInferred source MHz: $source_mhz\nPL0 divisors: $new_d0 / $new_d1"
foreach space [get_bd_addr_spaces] {
    puts $f "Address space: $space"
    foreach seg [get_bd_addr_segs -of_objects $space] {
        puts $f "  $seg OFFSET=[get_property OFFSET $seg] RANGE=[get_property RANGE $seg]"
    }
}
close $f

reset_target all $bd_file
generate_target all $bd_file
set wrappers [make_wrapper -files $bd_file -top]
foreach wrapper $wrappers {
    if {![llength [get_files -quiet $wrapper]]} {add_files -norecurse $wrapper}
}
set_property top Ultra96_Design_wrapper [get_filesets sources_1]
update_compile_order -fileset sources_1

# Rebuild rather than export results from the previous IP/clock configuration.
reset_run synth_1
launch_runs synth_1 -jobs $jobs
wait_on_run synth_1
finished synth_1
open_run synth_1
report_utilization -hierarchical -file [file join $reports utilization-synth.rpt]
report_timing_summary -delay_type min_max -file [file join $reports timing-synth.rpt]
close_design
launch_runs impl_1 -to_step route_design -jobs $jobs
wait_on_run impl_1
finished impl_1
open_run impl_1
report_utilization -hierarchical -file [file join $reports utilization-postroute.rpt]
report_timing_summary -delay_type min_max -report_unconstrained -file [file join $reports timing-postroute.rpt]
report_route_status -file [file join $reports route-status.rpt]
report_clocks -file [file join $reports clocks.rpt]
check_timing -verbose -file [file join $reports check-timing.rpt]
report_drc -file [file join $reports drc.rpt]
foreach kind {max min} {
    set worst [get_timing_paths -quiet -delay_type $kind -max_paths 1]
    if {![llength $worst]} {error "No $kind timing path found; check clock constraints"}
    if {[get_property SLACK [lindex $worst 0]] < 0} {
        set f [open [file join $reports timing-failed.txt] w]
        puts $f "$kind slack: [get_property SLACK [lindex $worst 0]] ns"
        close $f
        error "Post-route $kind timing failed. See $reports; no deployment files exported."
    }
}
# Setup/hold checks alone do not cover minimum clock pulse widths.
set pulse_slack [routed_pulse_slack [file join $reports timing-postroute.rpt]]
puts "Post-route worst pulse-width slack: $pulse_slack ns"
if {$pulse_slack < 0} {
    set f [open [file join $reports timing-failed.txt] w]
    puts $f "Pulse-width slack: $pulse_slack ns"
    close $f
    error "Post-route pulse-width timing failed; no deployment files exported"
}
close_design
launch_runs impl_1 -to_step write_bitstream -jobs $jobs
wait_on_run impl_1
finished impl_1
open_run impl_1

# Export matching bit/HWH via one XSA. PYNQ requires the same file basename.
set xsa [file join $reports Ultra96_Design_wrapper.xsa]
write_hw_platform -fixed -include_bit -force $xsa
set entries [split [exec unzip -Z1 $xsa] "\n"]
set hwh_entries [lsearch -all -inline -glob $entries *Ultra96_Design.hwh]
set hwh [one $hwh_entries "Ultra96_Design.hwh in XSA"]
exec unzip -p $xsa $hwh > [file join $out Ultra96_Design_wrapper.hwh]
set bit [file join [get_property DIRECTORY [get_runs impl_1]] Ultra96_Design_wrapper.bit]
if {![file isfile $bit]} {error "Missing generated bitstream: $bit"}
file copy $bit [file join $out Ultra96_Design_wrapper.bit]
file copy $hw_header [file join $out xgemv_q2k_u96_hw.h]
puts "Q6 build exported to $out"
puts "Review check-timing.rpt (including no_clock pins), route-status.rpt and DRC before deployment."
puts "PL0 is the 100 MHz MMCM reference, not the accelerator clock. Driver PL0 clock logs will report the reference rate."

# Written last: callers must require this marker, not just a zero tool exit code.
set f [open [file join $out build-success.txt] w]
puts $f "Accelerator MHz: [expr {$accel_hz/1.0e6}]
PL0 reference MHz: [expr {$actual_hz/1.0e6}]
IP: $vlnv"
close $f
close_project
