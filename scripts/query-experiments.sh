#!/usr/bin/env bash

trap "exit 1" SIGINT

usage() {
    echo "Usage: $0 <tpch|other|secretflow> <sf> <protocol> <threads> <enviro=lan> <query_range=1..22>"
    echo "  secretflow: protocol 2 (Beaver 2PC, -DTRIPLES=ZERO) or 5 (ASTRA, 3 processes)"
    echo "Optional environment variables:"
    echo "  REPS=<n>             repetitions per query (default 1)"
    echo "  COMM_THREADS=<n>     NoCopy communicator threads (default: 4 for lan/same, -1 for wan)"
    echo "  BATCH_SIZE=<n>       batch size (default: -12 for lan/same, -1 for wan)"
    echo "  DATA_SEED=<n>        pass '-D <n>' to the query so all parties generate identical data"
    echo "  SF_QUERIES=\"a b\"     secretflow only: override the query list"
    echo "  ORQ_SKIP_WAN_SIM=1   never touch the cluster's tc/netem rules (they are left as they are)"
    exit 1
}

(( $# < 3 )) && usage

cd $(dirname $0)

EXP_TYPE=$1

SCALE_FACTOR=$2
PROTOCOL=$3
THREADS=$4

# Default to LAN.
ENVIRO=${5:-lan}
# Default to all 22 TPC-H queries.
QUERY_RANGE=${6:-1..22}

REPS=${REPS:-1}

if [[ $ENVIRO != "wan" ]]; then
    BATCH_SIZE=${BATCH_SIZE:--12}
    COMM_THREADS=${COMM_THREADS:-4}
else
    BATCH_SIZE=${BATCH_SIZE:--1}
    COMM_THREADS=${COMM_THREADS:--1}
fi

COMM=nocopy

if [[ $ENVIRO == "same" ]]; then
    COMM=mpi
fi

# Number of processes: ASTRA (protocol 5) uses 3, every other protocol uses its own number.
if [[ $PROTOCOL -eq 5 ]]; then
    NUM_PARTIES=3
else
    NUM_PARTIES=$PROTOCOL
fi

# node1 node2 ... (node0 is this machine)
REMOTE_NODES=""
for (( i=1; i<NUM_PARTIES; i++ )); do
    REMOTE_NODES="$REMOTE_NODES node$i"
done

EXP_ARGS=()
if [[ -n $DATA_SEED ]]; then
    EXP_ARGS+=(-a "-D $DATA_SEED")
fi

PROFILING_MODE=1

if [[ $PROFILING_MODE -eq 1 ]]; then
    CMAKE="-DTRIPLES=ZERO -DEXTRA=-DQUERY_PROFILE=1"
else
    echo "WARNING: Profiling mode is OFF."
    CMAKE="-DEXTRA="
fi

if [[ $EXP_TYPE == "tpch" ]]; then
    query_list=$(eval echo q{$QUERY_RANGE})
    echo $query_list
elif [[ $EXP_TYPE == "other" ]]; then
    query_list=$(ls ../bench/queries/other/*.cpp | xargs -n1 basename | sed 's/\.cpp//')
elif [[ $EXP_TYPE == "secretflow" ]]; then

    # Force profiling mode 0 for secretflow queries
    PROFILING_MODE=0

    # secretflow experiments
    query_list=${SF_QUERIES:-$(echo sf-{q1,q6,q12,q14,q1-mod})}

    # confirm secretflow setup:
    #   - protocol 2 (Beaver 2PC, zero triples = trusted-third-party-style baseline) or
    #     protocol 5 (ASTRA 3PC: P0 offline helper, P1/P2 data owners)
    #   - profiling mode OFF (we use SQL for plaintext)
    #   - LAN, WAN or SAME environment

    if [[ $PROTOCOL -ne 2 && $PROTOCOL -ne 5 ]]; then
        echo "Must use protocol 2 (2PC) or 5 (ASTRA) for SecretFlow."
        exit 1
    fi

    # make sure not in profiling mode
    if [[ $PROFILING_MODE -ne 0 ]]; then
        echo "Turn off profiling mode before running SecretFlow queries."
        exit 1
    fi

    if [[ $ENVIRO != "same" && $ENVIRO != "lan" && $ENVIRO != "wan" ]]; then
        echo "SecretFlow experiments must be run in the same, lan or wan environment."
        exit 1
    fi

    # -DPRINT_COMMUNICATOR_STATISTICS enables the byte counters (both protocols) and, for ASTRA,
    # the [=WAIT] communicator wait timers. It is on for both protocols so they carry the same
    # instrumentation overhead.
    if [[ $PROTOCOL -eq 5 ]]; then
        # (TRIPLES is irrelevant for ASTRA; the space keeps argparse from reading the value as a flag)
        CMAKE="-DTRIPLES=ZERO -DEXTRA=-DPRINT_COMMUNICATOR_STATISTICS"
    else
        CMAKE="-DTRIPLES=ZERO -DEXTRA=-DPRINT_COMMUNICATOR_STATISTICS"
    fi
else
    usage
    exit 1
fi

if [[ -n $ORQ_SKIP_WAN_SIM ]]; then
    echo "ORQ_SKIP_WAN_SIM is set: leaving the cluster's tc/netem rules as they are."
elif [[ $ENVIRO == "wan" ]]; then
    ./comm/cluster-wan-sim.sh on $REMOTE_NODES
else
    echo "NOTE: $ENVIRO run: turning OFF the netem WAN simulation on this node and:$REMOTE_NODES"
    echo "      (set ORQ_SKIP_WAN_SIM=1 to leave tc/netem untouched)"
    ./comm/cluster-wan-sim.sh off $REMOTE_NODES
fi

# Record the network state (qdisc + RTT) of every node.
snapshot_net() {
    echo "== $(date) $(hostname --short)"
    tc qdisc show 2>&1 | grep -v "fq_codel\|noqueue\|mq 0:"
    for n in $REMOTE_NODES; do
        echo "-- $n"
        ssh -o BatchMode=yes -o ConnectTimeout=5 $n "tc qdisc show | grep -v 'fq_codel\|noqueue\|mq 0:'" 2>&1
        ping -c 3 -q $n 2>&1 | tail -2
    done
}

folder="../results/query-benchmark/$EXP_TYPE/$(date +%m%d-%H%M)-${PROTOCOL}PC-$ENVIRO-SF${SCALE_FACTOR}"
mkdir -p $folder
mkdir -p $folder/raw_data

cat <<EOF > $folder/meta.txt
Timestamp: $(date)

Git commit: $(git rev-parse HEAD)

Git status: $(git status)

Command line: $0 $*

Args:
EXP_TYPE=$EXP_TYPE
SCALE_FACTOR=$SCALE_FACTOR
PROTOCOL=$PROTOCOL
NUM_PARTIES=$NUM_PARTIES
THREADS=$THREADS
ENVIRO=$ENVIRO
BATCH_SIZE=$BATCH_SIZE
COMM=$COMM
COMM_THREADS=$COMM_THREADS
PROFILING_MODE=$PROFILING_MODE
QUERY_RANGE=$QUERY_RANGE
REPS=$REPS
DATA_SEED=$DATA_SEED
ORQ_SKIP_WAN_SIM=$ORQ_SKIP_WAN_SIM
CMAKE=$CMAKE
QUERIES=$query_list

Network status:
$(ip a)

Simulator status:
$(tc qdisc)

Network snapshot (qdisc + ping):
$(snapshot_net)

CPU: ($(hostname))
$(lscpu)
EOF

first=1
for query in $query_list; do
    # if not first, sleep a bit to prevent socket issues
    if [[ $first -eq 0 ]]; then
        sleep 30
        first=0
    fi

    output_file=$folder/raw_data/$query.txt

    echo -e "Query $query | Scale Factor $SCALE_FACTOR | Protocol $PROTOCOL | Threads $THREADS\n" | tee -a $output_file

    snapshot_net > $folder/raw_data/$query.net-before.txt 2>&1

    ./run_experiment.py -e $REPS -m "${CMAKE}" -x node -p $PROTOCOL -s $ENVIRO \
        -c $COMM -n $COMM_THREADS -f $SCALE_FACTOR -T $THREADS -b $BATCH_SIZE \
        "${EXP_ARGS[@]}" $EXTRA $query 2>&1 | tee -a $output_file

    snapshot_net > $folder/raw_data/$query.net-after.txt 2>&1

    # Pre-build the remaining TPC-H queries once (not needed for secretflow/other).
    if [[ $first -eq 1 && $EXP_TYPE == "tpch" ]]; then
        ( cd ../build; make -j tpch-queries )
    fi

    first=0
done

if [[ -z $ORQ_SKIP_WAN_SIM && $ENVIRO == "wan" ]]; then
    ./comm/cluster-wan-sim.sh off $REMOTE_NODES
fi
