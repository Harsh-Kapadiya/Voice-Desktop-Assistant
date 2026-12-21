#!/bin/bash
# Installs or updates the Friday server on Ubuntu and keeps it running (also after reboots).
# Run from anywhere:  bash friday-server/setup.sh
set -e
cd "$(dirname "$0")"

echo "== Installing Python packages =="
sudo apt-get update -qq
sudo apt-get install -y -qq python3-venv >/dev/null
python3 -m venv venv
venv/bin/pip install -q --upgrade pip
venv/bin/pip install -q -r requirements.txt

if [ ! -f .env ]; then
  echo
  read -rsp "Paste your Groq API key (it won't show) and press Enter: " key; echo
  key=$(echo "$key" | tr -d '[:space:]')
  case "$key" in gsk_*) ;; *) echo "That doesn't look like a Groq key (should start with gsk_)"; exit 1;; esac
  printf 'GROQ_API_KEY=%s\nDEVICE_TOKEN=%s\n' "$key" "$(openssl rand -hex 16)" > .env
  chmod 600 .env
fi

echo "== Starting the Friday service =="
sudo tee /etc/systemd/system/friday.service >/dev/null <<EOF
[Unit]
Description=Friday desktop buddy server
After=network-online.target
Wants=network-online.target

[Service]
User=$USER
WorkingDirectory=$PWD
EnvironmentFile=$PWD/.env
ExecStart=$PWD/venv/bin/uvicorn server:app --host 0.0.0.0 --port 80
AmbientCapabilities=CAP_NET_BIND_SERVICE
Restart=always

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl daemon-reload
sudo systemctl enable -q friday
sudo systemctl restart friday
sleep 3

if curl -fs http://localhost/ >/dev/null; then
  ip=$(curl -s -4 --max-time 5 https://ifconfig.me || echo "YOUR-VM-IP")
  token=$(grep DEVICE_TOKEN .env | cut -d= -f2)
  echo
  echo "Friday server is running."
  echo "  Device token : $token"
  echo "  Test it      : http://$ip/demo?token=$token&q=Tell me a fun fact"
  echo "  Live log     : journalctl -u friday -f"
else
  echo "The server didn't start. Last log lines:"
  sudo journalctl -u friday -n 30 --no-pager
fi
