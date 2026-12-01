# In Vivado, open the implemented design for the ACTUAL tested bitstream first:
# open_run impl_1
# source /path/to/profile_vivado.tcl
# Optional env Q3_VIVADO_REPORT_DIR.
set out [file normalize q3-vivado-reports]
if {[info exists ::env(Q3_VIVADO_REPORT_DIR)]} {set out $::env(Q3_VIVADO_REPORT_DIR)}
file mkdir $out
report_utilization -hierarchical -file [file join $out utilization.rpt]
report_timing_summary -file [file join $out timing.rpt]
report_clocks -file [file join $out clocks.rpt]
report_clock_utilization -file [file join $out clock-utilization.rpt]
report_power -file [file join $out power-estimate.rpt]
set f [open [file join $out version.txt] w]
puts $f [version]
puts $f "Design: [current_design]"
close $f
# Open the block design before sourcing to also capture its connectivity/addressing.
if {![catch {current_bd_design} bd] && $bd ne ""} {
    write_bd_tcl -force [file join $out block-design.tcl]
    set f [open [file join $out address-map.txt] w]
    foreach space [get_bd_addr_spaces] {
        puts $f "Address space: $space"
        foreach seg [get_bd_addr_segs -of_objects $space] {
            puts $f "$seg OFFSET=[get_property OFFSET $seg] RANGE=[get_property RANGE $seg]"
        }
    }
    close $f
}
