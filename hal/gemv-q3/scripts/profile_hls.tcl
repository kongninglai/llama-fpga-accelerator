# Run on the server: vitis_hls -f /path/to/profile_hls.tcl
# Optional env Q3_HLS_CLOCK_NS (default 10), Q3_HLS_PART.
set repo [file normalize [file join [file dirname [info script]] ../../..]]
set src [file join $repo hls/gemv-q3/src]
set work [file join $repo hls/gemv-q3/build/profile]
file mkdir $work
cd $work
# Vitis HLS 2022.2 rejects '/' inside the project name.
open_project q3_profile
set_top gemv_q2k_u96
add_files [file join $src gemv_q2k_u96.cpp] -cflags "-I$src"
add_files -tb [file join $src gemv_q2k_u96_tb.cpp] -cflags "-I$src"
open_solution solution1 -flow_target vivado
set part xczu3eg-sbva484-1-e
if {[info exists ::env(Q3_HLS_PART)]} {set part $::env(Q3_HLS_PART)}
set_part $part
set period 10
if {[info exists ::env(Q3_HLS_CLOCK_NS)]} {set period $::env(Q3_HLS_CLOCK_NS)}
create_clock -period $period -name default
csim_design
csynth_design
cosim_design -enable_dataflow_profiling -trace_level all
exit
