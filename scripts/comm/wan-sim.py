#!/usr/bin/env python3

import argparse
import ipaddress
import socket
import subprocess
import sys

# Simulated WAN (modeling AWS-GCP interconnect) uses 12Gbps and 13 ms RTT.
BANDWIDTH_LIMIT = "12Gbit"

# this is the PER LINK latency; actual RTT will be double.
# e.g. 40ms => 80ms RTT.
LATENCY = "6.5ms"

def get_interface_for_host(host):
    try:
        print(f"Checking {host} => ", end='')
        try:
            ipaddress.ip_address(host)
            ip = host
        except ValueError:
            ip = subprocess.getoutput(f"dig +short {host}").split('\n')[-1]
            if not ip:
                try:
                    ip = socket.gethostbyname(host)
                except OSError:
                    ip = ""
        print(f"{ip} => ", end='')
        result = subprocess.run(['ip', 'route', 'get', ip], capture_output=True, text=True, check=True)
        output = result.stdout.split()
        if "dev" in output:
            iface = output[output.index("dev") + 1]
            print(iface)
            return iface
    except subprocess.CalledProcessError:
        pass

    print("???")
    return None

def main():
    parser = argparse.ArgumentParser(description="Configure WAN simulator")

    parser.add_argument('state', choices=['on', 'off'], help="Turn simulator on or off")

    iface_group = parser.add_mutually_exclusive_group(required=True)
    iface_group.add_argument('-i', '--iface', type=str, help="Interface to simulate WAN over")
    iface_group.add_argument('-H', '--host', type=str, help="Auto-determine interface via this host")

    parser.add_argument('--rate', type=str, default=BANDWIDTH_LIMIT, help="Egress rate limit (tc syntax, e.g. 100Mbit)")
    parser.add_argument('--delay', type=str, default=LATENCY, help="One-way delay per node (tc syntax); RTT = 2x")
    parser.add_argument('--limit', type=int, default=None, help="netem queue limit in packets (default: tc default)")

    args = parser.parse_args()

    if args.iface:
        iface = args.iface
    if args.host:
        iface = get_interface_for_host(args.host)
        if not iface:
            print(f"Error: Unable to determine the interface for host {args.host}.", file=sys.stderr)
            sys.exit(1)

    # need to reset either way
    subprocess.run(f"sudo -S tc qdisc del dev {iface} root", shell=True)

    if args.state == 'on':
        lim = f" limit {args.limit}" if args.limit else ""
        print(f"Enabling WAN on {iface}@ {args.rate}, {args.delay}{lim}")
        subprocess.run(f'sudo -S tc qdisc add dev {iface} root netem{lim} rate {args.rate} delay {args.delay}',
                        shell=True)
    else:
        print(f"Disabled WAN on {iface}...")

if __name__ == "__main__":
    main()
