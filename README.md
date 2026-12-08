# xscreen-monitor

placement personalisé des érans

Prérequis
```
sudo apt install libx11-dev libxrandr-dev
```

Installation
```
make
make install
```

Ajouter dans la config i3
```
exec --no-startup-id ~/.local/bin/xscreen-monitor
```

Avec logs (utile pour diagnostiquer la détection au démarrage)
```
exec --no-startup-id sh -c '~/.local/bin/xscreen-monitor > /tmp/xscreen-monitor.log 2>&1'
```
