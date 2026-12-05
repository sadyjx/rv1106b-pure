#!/bin/bash
# 收 N 个 MQTT 消息（每片≤4000B）拼成 files 个整文件，与 srcfile 逐文件 SHA256 比对。
set -eu
files=${1:?files}
srcfile=${2:?srcfile}
tag=${3:-recv}
OUT=${4:-/tmp/ac658_matrix_logs}
ENV_FILE=${MQTT_ENV:-/home/yjx/rv1106b/.secrets/mqtt.env}
STRESS=$(dirname "$0")
recv="/tmp/recv_${tag}.bin"
sz=$(wc -c <"$srcfile")
msg_count=$((files * (sz + 3999) / 4000))
MQTT_SUB_WAIT=600 MQTT_ENV="$ENV_FILE" bash "$STRESS/recv_img.sh" "$msg_count" "$recv" | tee "$OUT/${tag}_recv.txt"
python3 -c "
import sys,hashlib
p=open(sys.argv[1],'rb').read()
src=open(sys.argv[2],'rb').read()
sz=len(src)
files=int(sys.argv[3])
src_h=hashlib.sha256(src).hexdigest()
need=sz*files
ok=(len(p)==need) and all(hashlib.sha256(p[i*sz:(i+1)*sz]).hexdigest()==src_h for i in range(files))
print('mqtt_msgs',len(p),'need_bytes',need,'files',files,'match_src',ok,'src_sha256',src_h)
" "$recv" "$srcfile" "$files" | tee "$OUT/${tag}_sha_parts.txt"
