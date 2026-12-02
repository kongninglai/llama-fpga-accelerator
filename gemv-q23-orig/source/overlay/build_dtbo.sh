#!/bin/sh
set -eu
dtc -@ -I dts -O dtb -o Ultra96_Design_wrapper.dtbo gemv_q2k_u96.dts
