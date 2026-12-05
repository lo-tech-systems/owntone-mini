#!/bin/sh
# Faults for one bed receiver, run inside its sidecar (which shares the
# receiver's network namespace) with docker exec. RTSP_PORT is the receiver's
# RTSP port. Only one fault is armed at a time: each mode clears the last.
#
#   fault.sh clear                      no fault
#   fault.sh refuse                     new RTSP connections get a TCP reset
#   fault.sh blackhole                  RTSP packets dropped, new and live
#   fault.sh drop-live                  owntone's next packet on a live RTSP
#                                       connection is answered with a reset
#                                       (the receiver's end is left open)
#   fault.sh stall                      a live RTSP connection goes silent
#   fault.sh proxy error N METHOD [URI] the method proxy answers METHOD with N
#   fault.sh proxy blackhole-after METHOD [URI]
#                                       the proxy passes METHOD, then answers
#                                       nothing more on that connection
#   fault.sh poke                       close the receiver's half of a
#                                       connection owntone has lost (after
#                                       drop-live is cleared)
#   fault.sh throttle RATE [DELAY_MS]   everything sent to this receiver is policed to RATE, replies delayed DELAY_MS
#   fault.sh blackout [keep-mdns]       every packet dropped both ways; keep-mdns lets UDP 5353 through
#   fault.sh selftest                   arms and clears a throttle, so the host kernel is known to allow it
#   fault.sh status                     the armed rules and the proxy
#   fault.sh trace                      the proxy's request trace
set -eu

PORT="${RTSP_PORT:?RTSP_PORT is not set}"
PROXY_PORT=7701
IFACE="${BED_IFACE:-eth0}"
TRACE=/tmp/proxy-trace.jsonl

chains() {
  iptables -N BEDFAULT 2>/dev/null || true
  iptables -N BEDOUT 2>/dev/null || true
  iptables -t nat -N BEDNAT 2>/dev/null || true
  iptables -C INPUT -j BEDFAULT 2>/dev/null || iptables -I INPUT -j BEDFAULT
  iptables -C OUTPUT -j BEDOUT 2>/dev/null || iptables -I OUTPUT -j BEDOUT
  iptables -t nat -C PREROUTING -j BEDNAT 2>/dev/null || iptables -t nat -I PREROUTING -j BEDNAT
}

clear_all() {
  chains
  iptables -F BEDFAULT
  iptables -F BEDOUT
  iptables -t nat -F BEDNAT
  tc qdisc del dev "$IFACE" ingress 2>/dev/null || true
  tc qdisc del dev "$IFACE" root 2>/dev/null || true
  pkill -f /fault/methodproxy.py 2>/dev/null || true
  : > "$TRACE"
}

start_proxy() {
  python3 /fault/methodproxy.py --listen "$PROXY_PORT" --target "$PORT" --trace "$TRACE" "$@" \
    > /tmp/proxy.log 2>&1 &
  # The redirect goes in only once the proxy listens, or a connection made in
  # between would be refused
  i=0
  while ! grep -q listening /tmp/proxy.log 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 50 ] && { echo "proxy did not start" >&2; cat /tmp/proxy.log >&2; exit 1; }
    sleep 0.1
  done
  iptables -t nat -A BEDNAT -p tcp --dport "$PORT" -j REDIRECT --to-ports "$PROXY_PORT"
}

mode="${1:-status}"
[ $# -gt 0 ] && shift

case "$mode" in
  clear)
    clear_all ;;
  refuse)
    clear_all
    iptables -A BEDFAULT ! -i lo -p tcp --dport "$PORT" --syn -j REJECT --reject-with tcp-reset ;;
  blackhole)
    clear_all
    iptables -A BEDFAULT ! -i lo -p tcp --dport "$PORT" -j DROP ;;
  drop-live)
    clear_all
    iptables -A BEDFAULT ! -i lo -p tcp --dport "$PORT" -m conntrack --ctstate ESTABLISHED \
      -j REJECT --reject-with tcp-reset ;;
  stall)
    clear_all
    iptables -A BEDFAULT ! -i lo -p tcp --dport "$PORT" -m conntrack --ctstate ESTABLISHED -j DROP ;;
  proxy)
    clear_all
    kind="${1:?proxy needs error or blackhole-after}"; shift
    case "$kind" in
      error)
        status="${1:?error needs a status}"; method="${2:?error needs a method}"
        start_proxy --mode error --status "$status" --method "$method" ${3:+--uri "$3"} ;;
      blackhole-after)
        method="${1:?blackhole-after needs a method}"
        start_proxy --mode blackhole-after --method "$method" ${2:+--uri "$2"} ;;
      *)
        echo "unknown proxy fault: $kind" >&2; exit 2 ;;
    esac ;;
  throttle)
    # Everything owntone-mini sends to this receiver (RTSP, the buffered data
    # connection, control and timing UDP, PTP, mDNS) is policed to RATE on
    # ingress; everything the receiver sends back is delayed DELAY ms on egress
    clear_all
    rate="${1:?throttle needs a rate, for example 64kbit}"; delay="${2:-0}"
    tc qdisc add dev "$IFACE" handle ffff: ingress
    tc filter add dev "$IFACE" parent ffff: protocol all prio 1 u32 match u32 0 0 \
      action police rate "$rate" burst 16k conform-exceed drop
    if [ "$delay" -gt 0 ]; then
      tc qdisc add dev "$IFACE" root netem delay "${delay}ms"
    fi ;;
  blackout)
    # Every packet dropped, both ways, every port and protocol. With keep-mdns
    # the receiver's mDNS (UDP 5353) still passes, so owntone-mini does not
    # also lose the device from its list during a long blackout
    clear_all
    if [ "${1:-}" = keep-mdns ]; then
      iptables -A BEDFAULT ! -i lo -p udp --dport 5353 -j ACCEPT
      iptables -A BEDOUT ! -o lo -p udp --dport 5353 -j ACCEPT
    fi
    iptables -A BEDFAULT ! -i lo -j DROP
    iptables -A BEDOUT ! -o lo -j DROP ;;
  selftest)
    # The host kernel must offer sch_ingress, cls_u32, act_police and sch_netem
    # to a NET_ADMIN container; arms a throttle with a delay, shows it, clears it
    "$0" throttle 1mbit 10
    tc qdisc show dev "$IFACE"
    tc filter show dev "$IFACE" parent ffff:
    clear_all
    echo "fault selftest ok" ;;
  poke)
    # After drop-live is lifted: close the receiver's half of the lost
    # connection (see poke.py)
    python3 /fault/poke.py "$PORT" ;;
  status)
    chains
    iptables -S BEDFAULT
    iptables -S BEDOUT
    iptables -t nat -S BEDNAT
    tc qdisc show dev "$IFACE"
    tc filter show dev "$IFACE" parent ffff: 2>/dev/null || true
    pgrep -fa /fault/methodproxy.py || true ;;
  trace)
    cat "$TRACE" 2>/dev/null || true ;;
  *)
    echo "unknown mode: $mode" >&2; exit 2 ;;
esac
