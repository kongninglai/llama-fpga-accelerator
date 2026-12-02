# Q3_SWEEP_API=1
# Run on the build server from any directory:
#   vitis_hls -f /path/to/hls/gemv-q3/run_hls.tcl
# Default: C simulation, synthesis, RTL co-simulation, then IP export.
# Overrides: Q3_HLS_CLOCK_NS, Q3_HLS_PART, Q3_HLS_COSIM=0, Q3_HLS_EXPORT=0.
set here [file dirname [file normalize [info script]]]
set work [file join $here build]
if {[info exists ::env(Q3_HLS_WORK_DIR)]} {set work [file normalize $::env(Q3_HLS_WORK_DIR)]}
set ip_version 1.2
if {[info exists ::env(Q3_IP_VERSION)]} {set ip_version $::env(Q3_IP_VERSION)}
file mkdir $work
cd $work
# Vitis HLS 2022.2 requires a project name without slashes.
open_project -reset gemv_q236
set_top gemv_q2k_u96
add_files [file join $here src/gemv_q2k_u96.cpp] -cflags "-I[file join $here src]"
add_files -tb [file join $here src/gemv_q2k_u96_tb.cpp] -cflags "-I[file join $here src]"
open_solution -reset solution1 -flow_target vivado
set part xczu3eg-sbva484-1-i
if {[info exists ::env(Q3_HLS_PART)]} {set part $::env(Q3_HLS_PART)}
set_part $part
set period 5.0
if {[info exists ::env(Q3_HLS_CLOCK_NS)]} {set period $::env(Q3_HLS_CLOCK_NS)}
if {![string is double -strict $period] || $period <= 0} {
    error "Q3_HLS_CLOCK_NS must be a positive period in ns"
}
puts "HLS target: $period ns ([expr {1000.0/$period}] MHz)"
create_clock -period $period -name default
csim_design
csynth_design
if {![info exists ::env(Q3_HLS_COSIM)] || $::env(Q3_HLS_COSIM) ne "0"} {
    cosim_design -enable_dataflow_profiling -trace_level all
}
if {![info exists ::env(Q3_HLS_EXPORT)] || $::env(Q3_HLS_EXPORT) ne "0"} {
    # Version 1.2 distinguishes this 200 MHz resynthesis from the earlier Q6 IP.
    export_design -format ip_catalog -version $ip_version
}
exit
