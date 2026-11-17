#!/bin/bash
# show.sh START END (hex addrs, no 0x)
awk -v s=$((16#$1)) -v e=$((16#$2)) '{a=$1; sub(":","",a); v=strtonum("0x" a); if(v>=s && v<e) print}' /tmp/ib/ibec.s
