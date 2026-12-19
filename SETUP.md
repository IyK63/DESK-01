# Build DESK-01

## ESP32 display

1. Use the 2.8-inch ESP32-2432S028R board with a resistive touchscreen. In Arduino IDE, install the Espressif ESP32 boards package and the TFT_eSPI, XPT2046_Touchscreen and ArduinoJson 7 libraries.
2. Configure TFT_eSPI for the display driver and pins on your board revision. The [CYD community setup guide](https://github.com/witnessmenow/ESP32-Cheap-Yellow-Display/blob/main/SETUP.md) includes display configurations.
3. Download or clone this repository. In the `DESK01_Portrait` folder, copy `Desk01Example.h` to `Desk01Local.h`. Enter the name and password for your 2.4 GHz Wi-Fi network in the local copy. Git ignores this file.
4. Open `DESK01_Portrait.ino` in Arduino IDE, choose the board and port, then click **Verify** and **Upload**. The default portrait orientation has the USB connector at the bottom. Set `DESK_PORTRAIT_ROTATION` to `2` in the local settings to flip it.
5. Swipe left or right to change pages. Internet time is displayed at UTC+4. For direct weather, the ESP32 uses its certificate bundle to verify the Open-Meteo connection after its clock synchronizes.

## Optional Windows PC readings

1. On the Windows PC you want to monitor, install Python 3.8 or newer and double-click `Start-DESK-01.cmd` in the repository root. Keep the window open. The included helper uses the Python standard library and reads NVIDIA metrics through `nvidia-smi` when available.
2. When the launcher says **Ready on port 5000**, open [the local stats page](http://127.0.0.1:5000/stats) on that PC. A working response contains numbers for `cpu` and `ram`. If the page cannot be reached, check the launcher's last message for a missing Python installation or a port conflict.
3. On a phone connected to the same home network, try the **Phone check** URL printed by the launcher. This tests whether another device can reach the PC.
4. Enter the PC's LAN IPv4 address in `DESK_PC_HOST` in `Desk01Local.h`, then upload the sketch again. The PC performance page requests a new sample about every five seconds. Serial Monitor at 115200 baud shows connection and request results.

The launcher can create `Desk01Local.h` if it is missing. It preserves existing local settings. Leave `DESK_PC_HOST` empty for a clock, calendar and direct weather display.
