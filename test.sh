#!/bin/bash
./bin/echo_server 9001 > echo.log 2>&1 &
ECHO_PID=$!
./bin/gateway --config gateway.conf > gateway.log 2>&1 &
GW_PID=$!
sleep 12
echo "Connecting..."
nc -z localhost 8080
kill $ECHO_PID
kill -TERM $GW_PID
cat gateway.log
