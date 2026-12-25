# gemibot-web
web interface for gemini-cli-bot  and gemini-cli-bot v2.   if using V2 then it allows you to ping  local LLM host and online genini servers.  you can enable/disable   [/Exec outputs ]  for a clean output. so if webscraping it only displays the final answer and not  pages and pages of   scraping information or other  background  information. it also has password and  user  locks.  plus  the chat and  collaboration works within  browser windows 

just run ./Make  to compile it if the included  binary does not work for you

connect at localhost:8088 

web-interface with  [/exec output] disabled
![web-interface](https://github.com/krywenko/gemibot-web/blob/main/Screenshot_20261221_135850.png)

otherwise it would also show  other content from the scraping or other executable functions

![/exec Output](https://github.com/krywenko/gemibot-web/blob/main/Screenshot_20261221_135808.png)


1. Standard Linux Desktop / Server (systemd)

Place your compiled gemibot-web, index.html, and config.ini in /opt/gemibot/ (or adjust ExecStart and WorkingDirectory to match where you built them).
Create /etc/systemd/system/gemibot-web.service:
```
[Unit]
Description=Gemibot Web Interface Bridge
After=network.target gemibot.service
Wants=gemibot.service

[Service]
Type=simple
WorkingDirectory=/opt/gemibot
ExecStart=/opt/gemibot/gemibot-web --config /opt/gemibot/config.ini --ui /opt/gemibot/index.html
Restart=always
RestartSec=3
User=nobody
Group=nogroup

[Install]
WantedBy=multi-user.target
```

Enable & Start on Linux
```

sudo systemctl daemon-reload
sudo systemctl enable --now gemibot-web.service
sudo systemctl status gemibot-web.service
```
(If gemibot --server isn't a systemd unit yet, Wants=gemibot.service will safely ignore it—and gemibot-web will automatically keep retrying its connection to 127.0.0.1:8765 every 3 seconds until gemibot --server comes up.)

2. OpenWrt Router (procd init script)

OpenWrt uses /etc/init.d/ scripts managed by procd instead of systemd.
Place your cross-compiled gemibot-web binary in /usr/bin/gemibot-web, and place config.ini and index.html in /etc/gemibot/.

Create /etc/init.d/gemibot-web:

```
#!/bin/sh /etc/rc.common

START=99
STOP=10
USE_PROCD=1

PROG=/usr/bin/gemibot-web
CONF=/etc/gemibot/config.ini
UI=/etc/gemibot/index.html

start_service() {
    procd_open_instance
    procd_set_param command "$PROG" --config "$CONF" --ui "$UI"
    procd_set_param respawn 3600 5 0
    procd_set_param stdout 1
    procd_set_param stderr 1
    procd_close_instance
}
```

Enable & Start on OpenWrt

```
chmod +x /etc/init.d/gemibot-web
/etc/init.d/gemibot-web enable
/etc/init.d/gemibot-web start
```



config.ini Options
```

Key	Default	Description
host	127.0.0.1	IP address or hostname where gemibot --server is running.
port	8765	TCP port that gemibot --server listens on.
web_port	8088	HTTP port that gemibot-web binds to on 0.0.0.0 for browser access.
web_password	(empty)	Optional HTTP Basic Auth password. If blank or omitted, no login prompt is shown. Any username entered in the login popup becomes that browser session's user_id.
user_id (or user)	web	Default username registered with gemibot --server if no password/username is entered via HTTP Basic Auth.
backend	gemini	Default AI backend on startup (gemini for online or local for offline llama-server).
hide_exec	false	Accepts true/false, 1/0, yes/no, or on/off. When true, [Exec Output] blocks are hidden by default so only final answers show.

config.ini OptionsExport to Sheets
```
  added an https version so mic will work across network.  just edit file name to not have the https extension and compile with
  ```
  g++ -O2 -std=c++17 gemibot-web.cpp -o gemibot-web -lpthread -lssl -lcrypto
```
there also an universal phone /tablet compatible  index.html if you need one 
