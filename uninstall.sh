#!/bin/bash
PLIST="$HOME/Library/LaunchAgents/com.inkaarch.widestereo.bridge.plist"
launchctl unload "$PLIST" 2>/dev/null || true
rm -f "$PLIST"
sudo rm -f /usr/local/bin/widestereo-bridge
sudo rm -rf /Library/Audio/Plug-Ins/HAL/WideStereo.driver
sudo killall coreaudiod || true
echo "WideStereo uninstalled."
