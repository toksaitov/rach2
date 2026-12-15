#!/bin/sh
# visits.sh: the page of the user test's container: adds one to the count in
# /visits and shows it, with the name of the container that answered.
n=$(cat /visits/count 2> /dev/null || echo 0)
n=$((n + 1))
echo "$n" > /visits/count
printf 'Content-Type: text/html\r\n\r\n'
echo "<h1>Visit $n</h1><p>from container $(hostname)</p>"
