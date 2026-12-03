#!/usr/bin/env bash
set -u

PORT="${1:-8080}"
PROXY_URL="http://127.0.0.1:${PORT}"

B1_PID=""
B2_PID=""
B3_PID=""
PROXY_PID=""
CONFIG_BACKUP=""

GREEN='\033[0;32m'
YELLOW='\033[1;33m'
CYAN='\033[0;36m'
RED='\033[0;31m'
BOLD='\033[1m'
NC='\033[0m'

banner() {
    echo ""
    echo -e "${CYAN}${BOLD}================================================================${NC}"
    echo -e "${CYAN}${BOLD}  $1${NC}"
    echo -e "${CYAN}${BOLD}================================================================${NC}"
}

cleanup() {
    for pid in "$PROXY_PID" "$B1_PID" "$B2_PID" "$B3_PID"; do
        if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
            kill -SIGINT "$pid" 2>/dev/null || true
        fi
    done
    sleep 0.5
    for pid in "$PROXY_PID" "$B1_PID" "$B2_PID" "$B3_PID"; do
        if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
            kill -9 "$pid" 2>/dev/null || true
        fi
    done

    if [[ -n "$CONFIG_BACKUP" && -f "$CONFIG_BACKUP" ]]; then
        cp "$CONFIG_BACKUP" config/config.txt
        rm -f "$CONFIG_BACKUP"
    fi
}

trap cleanup EXIT INT TERM

# ------------------------------------------------------------------
banner "0. Compilare proiect (make)"
make
rm -f proxy.log

# Salvam o copie a config/config.txt ca sa il restauram la final
CONFIG_BACKUP=$(mktemp)
cp config/config.txt "$CONFIG_BACKUP"

# Ne asiguram ca pornim cu Round-Robin pentru Pasul 2
sed -i 's/^ALGORITHM .*/ALGORITHM round_robin/' config/config.txt

# ------------------------------------------------------------------
banner "1. Pornire 3 backend-uri (8081, 8082, 8083) + Proxy (port ${PORT})"
./backend_dummy 8081 > /tmp/demo_b1.log 2>&1 &
B1_PID=$!
./backend_dummy 8082 > /tmp/demo_b2.log 2>&1 &
B2_PID=$!
./backend_dummy 8083 > /tmp/demo_b3.log 2>&1 &
B3_PID=$!
sleep 0.4

./proxy_server "$PORT" > /tmp/demo_proxy_out.log 2>&1 &
PROXY_PID=$!
sleep 0.6

if ! kill -0 "$PROXY_PID" 2>/dev/null; then
    echo -e "${RED}[EROARE] proxy_server nu a pornit! Verifica daca portul ${PORT} este ocupat.${NC}"
    echo -e "${YELLOW}Poti rula demo pe alt port cu: ./demo.sh 9080${NC}"
    cat /tmp/demo_proxy_out.log
    exit 1
fi
echo -e "${GREEN}[OK] Backend-uri pornite (PIDs: $B1_PID, $B2_PID, $B3_PID) si Proxy pornit (PID: $PROXY_PID).${NC}"

# ------------------------------------------------------------------
banner "2. Test Load Balancing - Round-Robin (6 cereri consecutive)"
for i in 1 2 3 4 5 6; do
    resp=$(curl -s "$PROXY_URL")
    echo -e "  Cererea #${i} -> ${GREEN}${resp}${NC}"
done

# ------------------------------------------------------------------
banner "3. Verificare Endpoint Live GET /status"
curl -s "${PROXY_URL}/status"

# ------------------------------------------------------------------
banner "4. Test Toleranta la Picaj (FAILOVER): oprim backend 8081"
echo -e "${YELLOW}Oprim brusc backend-ul 8081 (PID: $B1_PID)...${NC}"
kill -SIGINT "$B1_PID" 2>/dev/null || true
wait "$B1_PID" 2>/dev/null || true
B1_PID=""
sleep 0.3

echo "Trimitem 2 cereri imediat (clientul NU trebuie sa primeasca eroare):"
for i in 1 2; do
    resp=$(curl -s "$PROXY_URL")
    echo -e "  Cererea Failover #${i} -> ${GREEN}${resp}${NC}"
done

# ------------------------------------------------------------------
banner "5. Test Health Check Thread: repornim backend 8081 si asteptam detectia automata"
./backend_dummy 8081 > /tmp/demo_b1.log 2>&1 &
B1_PID=$!
echo -e "${YELLOW}Backend 8081 repornit (PID: $B1_PID). Asteptam 6s sa ruleze thread-ul de Health Check...${NC}"
sleep 6
curl -s "${PROXY_URL}/status"

# ------------------------------------------------------------------
banner "6. Test SIGHUP Reload (trecem pe least_conn) + 6 cereri concurente"
sed -i 's/^ALGORITHM .*/ALGORITHM least_conn/' config/config.txt
echo -e "${YELLOW}Am schimbat config/config.txt -> ALGORITHM least_conn si trimitem SIGHUP...${NC}"
kill -SIGHUP "$PROXY_PID"
sleep 0.5

echo "Trimitem 6 cereri in paralel (concurente):"
CURL_PIDS=()
for i in 1 2 3 4 5 6; do
    (
        resp=$(curl -s "$PROXY_URL")
        echo -e "  Cererea paralela #${i} -> ${GREEN}${resp}${NC}"
    ) &
    CURL_PIDS+=($!)
done
wait "${CURL_PIDS[@]}"
sleep 0.3
curl -s "${PROXY_URL}/status"

# ------------------------------------------------------------------
banner "7. Test Alerta Critica (503 + PRIO:3 in coada POSIX): oprim toate backend-urile"
kill -SIGINT "$B1_PID" "$B2_PID" "$B3_PID" 2>/dev/null || true
wait "$B1_PID" "$B2_PID" "$B3_PID" 2>/dev/null || true
B1_PID=""
B2_PID=""
B3_PID=""
sleep 0.3

echo "Trimitem o cerere cand toate backend-urile sunt OFFLINE:"
curl -i -s "$PROXY_URL"

# ------------------------------------------------------------------
banner "8. Oprire curata (SIGINT) + Afisare proxy.log (coada POSIX cu prioritati)"
kill -SIGINT "$PROXY_PID"
wait "$PROXY_PID" 2>/dev/null || true
PROXY_PID=""

echo -e "${BOLD}--- Continut proxy.log (scris asincron de Logger Thread din coada cu prioritati) ---${NC}"
cat proxy.log

echo ""
echo -e "${GREEN}${BOLD}Demo finalizat cu succes! (config/config.txt a fost restaurat la forma initiala)${NC}"
rm -f /tmp/demo_b1.log /tmp/demo_b2.log /tmp/demo_b3.log /tmp/demo_proxy_out.log
