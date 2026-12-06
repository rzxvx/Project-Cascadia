#!/bin/bash
# show.sh ADDR(hex5) [n]: print the function starting at ADDR up to next func marker
awk -v f="; ---- func $1" 'index($0,f)==1{p=1;print;next} p&&/^; ---- func/{exit} p{print}' /tmp/fw/fw.lst | head -${2:-120}
