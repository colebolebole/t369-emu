#!/bin/bash
# Boot with one power-chip register bit preset at a time; summarise how far each run gets.
STEPS=${1:-300m}
summ() {  # file -> one-line signature
  f=$1
  pages=$(grep -m1 "peripheral pages" $f | wc -w); pages=$((pages-4))
  regs=$(grep -oE "\(([0-9]+) distinct" $f | grep -oE "[0-9]+")
  i2c=$(grep -oE "== I2C 50405000: [0-9]+" $f | grep -oE "[0-9]+$")
  errs=$(grep -oE "firmware errors: [0-9]+ reported, [0-9]+ fatal" $f | grep -oE "[0-9]+" | paste -sd/)
  pc=$(grep -oE "PC=[0-9a-f]+" $f | head -1)
  irqs=$(grep -oE "IRQs: taken [0-9]+" $f | grep -oE "[0-9]+$")
  rs=$(grep -oE "restarts: [0-9]+" $f | head -1 | grep -oE "[0-9]+$")
  echo "pages=$pages regs=$regs i2c=$i2c errs=$errs irqs=$irqs restarts=$rs $pc"
}
run() { ./t369emu.exe --steps $STEPS $2 > sweep/$1.txt 2>&1; echo "$1 $(summ sweep/$1.txt)"; }
run base ""
for reg in 01 02 03 04 05 06; do
  for bit in 01 02 04 08 10 20 40 80; do
    run r${reg}_$bit "--pmu $reg=$bit" &
    while [ $(jobs -r | wc -l) -ge 6 ]; do sleep 1; done
  done
done
wait
