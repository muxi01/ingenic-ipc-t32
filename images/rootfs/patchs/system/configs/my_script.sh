#!/bin/sh

echo "power on " > /tmp/poweron.log
ntpd -p ntp.aliyun.com -q
bu_app.1080 1 &

