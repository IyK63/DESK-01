# DESK-01

I built DESK-01 for my desk in Abu Dhabi. I wanted to check the time and the weather without switching windows on my computer. The result is a 2.8-inch ESP32 touchscreen in a case I 3D-printed. It stands vertically, and a swipe changes the page.

## On the display

| Page | What it does | Current status |
| --- | --- | --- |
| Clock and weather | Shows Abu Dhabi time, temperature, humidity, sunrise and sunset, with different icons for day and night. | Time and weather are working on my physical display. |
| Calendar | Lays out the current month and highlights today's date. | Implemented in the firmware. |
| PC performance | Reads CPU, GPU and RAM usage from a Windows helper over Wi-Fi. | In progress. The stats page is not loading on my Windows PC yet. |

## A design decision

When I turned the display upright, the touch controller still reported coordinates along the old landscape axes. The firmware maps those coordinates into portrait so a sideways swipe changes pages in the direction I expect.

I also wanted the clock and weather to be useful when my PC is off. The ESP32 gets the time over Wi-Fi. For weather, it tries the Windows helper if configured, then it can fetch the Abu Dhabi forecast directly from Open-Meteo.

## Explore the build

- The [Arduino sketch](DESK01_Portrait/DESK01_Portrait.ino) draws the three screens, handles touch and fetches data.
- The [Windows helper](windows/desk01_pc.py) reads the PC's counters and serves them at `/stats`. It also provides a weather feed at `/weather`.
- The [setup guide](SETUP.md) lists the hardware, libraries and steps to run it.

## My contribution

I chose the features, tested the interface on the ESP32 and 3D-printed the enclosure. I used ChatGPT to help write and debug the C++ and Python code.

Ismail Al Khoori
