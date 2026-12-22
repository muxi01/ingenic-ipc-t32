#!/bin/bash

if [ "$1" = "setup" ] ; then
    sudo ifconfig $2 up
    sudo ifconfig $2 192.168.172.2
    telnet 192.168.172.1
elif [ "$1" = "telnet" ] ; then
    telnet 192.168.172.1
elif [ "$1" = "setip" ] ; then 
    sudo ifconfig $2 192.168.172.2
fi 

