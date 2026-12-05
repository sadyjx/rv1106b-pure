#!/bin/bash
js_file=$1
ip=$2
cat $js_file | nc -u -b $2 8798