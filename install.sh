#!/bin/bash
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"

echo "Installing WideStereo.driver..."
sudo rm -rf /Library/Audio/Plug-Ins/HAL/WideStereo.driver
sudo cp -R "$DIR/WideStereo.driver" /Library/Audio/Plug-Ins/HAL/
sudo chown -R root:wheel /Library/Audio/Plug-Ins/HAL/WideStereo.driver
sudo chmod -R 755 /Library/Audio/Plug-Ins/HAL/WideStereo.driver

echo "Installing invisible widestereo-bridge..."
sudo mkdir -p /usr/local/bin
sudo cp "$DIR/widestereo-bridge" /usr/local/bin/widestereo-bridge
sudo chmod 755 /usr/local/bin/widestereo-bridge

PLIST="$HOME/Library/LaunchAgents/com.inkaarch.widestereo.bridge.plist"
mkdir -p "$HOME/Library/LaunchAgents"
cat << PLIST_EOF > "$PLIST"
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>com.inkaarch.widestereo.bridge</string>
    <key>ProgramArguments</key>
    <array>
        <string>/usr/local/bin/widestereo-bridge</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
</dict>
</plist>
PLIST_EOF

echo "Restarting coreaudiod..."
sudo killall coreaudiod || true
sleep 2
launchctl unload "$PLIST" 2>/dev/null || true
launchctl load "$PLIST"

echo "Done! Select 'MacBook Pro Speakers' (WideStereo) in Sound Settings."
