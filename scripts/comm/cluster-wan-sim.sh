#!/usr/bin/env bash

cd $(dirname $0)

CONTROL=$1

shift

NODES=$*

# Optional extra wan-sim.py options, e.g. WAN_ARGS="--rate 100Mbit --delay 10ms --limit 100000"
WAN_ARGS=${WAN_ARGS:-}

me=$(hostname --short)

for n in $NODES
do
    echo $me
    ./wan-sim.py $CONTROL -H $n $WAN_ARGS

    # assume nodeX access node0 with same interface as it does nodeY
    scp ./wan-sim.py $n:~/
    # The remote node may not resolve our hostname, so give it our IP on the route towards it.
    nip=$(getent ahostsv4 $n | awk '{print $1; exit}')
    myip=$(ip -4 route get $nip | sed -n 's/.* src \([0-9.]*\).*/\1/p')
    ssh $n ./wan-sim.py $CONTROL -H ${myip:-$me} $WAN_ARGS
done
