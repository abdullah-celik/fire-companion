#!/bin/bash
# Stop the model server and prompt relay on the Jetson.
# Note: cron's ensure-running.sh will start them again within 5 minutes;
# comment out its crontab lines (crontab -e) to keep them stopped.
pkill -x llama-server && echo "stopped llama-server"
pkill -f 'python3 .*prompt_relay' && echo "stopped prompt relay"
exit 0
