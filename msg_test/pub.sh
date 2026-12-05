#!/bin/bash
js_file=$1

# cat $js_file | tr '\n' ' ' | tr '"' '\"' | xargs -0 -I {} mosquitto_pub -h localhost -t /hc/dev/8c:5c:53:18:38:7d -m "{}"
cat $js_file | tr '\n' ' ' | tr '"' '\"' | xargs -0 -I {} mosquitto_pub -h localhost -t /hc/dev/8c:5c:53:18:3f:4d -m "{}"