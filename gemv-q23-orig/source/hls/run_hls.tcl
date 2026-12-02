set sources [file dirname [file normalize [info script]]]
set part xczu3eg-sbva484-1-i
set period 6.667
if {[info exists ::env(U96_PART)]} {set part $::env(U96_PART)}
if {[info exists ::env(U96_CLOCK_NS)]} {set period $::env(U96_CLOCK_NS)}
open_project ultra96_q2k_pt5
set_top gemv_q2k_u96
add_files [file join $sources gemv_q2k_u96.cpp]
add_files [file join $sources gemv_q2k_u96.h]
add_files -tb [file join $sources gemv_q2k_u96_tb.cpp]
open_solution solution1
set_part $part
create_clock -period $period -name default
csim_design
csynth_design
cosim_design -trace_level none
export_design -format ip_catalog
exit
