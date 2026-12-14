# DESK-01

An ESP32 touchscreen for checking the weather, my PC’s performance and the calendar without switching windows on my computer.

## Three screens, one swipe at a time

| Screen | What it shows |
| --- | --- |
| Clock and weather | Local time and Abu Dhabi weather with day and night icons |
| PC performance | CPU, GPU and RAM usage from my Windows 11 PC |
| Calendar | The month at a glance |

## How it works

I split the project between a Windows PC and a 2.8-inch ESP32 touchscreen. The PC gathers the data and runs a small Python server using Flask. The ESP32 requests the data over Wi-Fi, draws the screens and responds to swipes.

| Flask endpoint | Data sent to the display |
| --- | --- |
| `/stats` | CPU, GPU and RAM usage |
| `/weather` | Weather conditions in Abu Dhabi |

Both feeds depend on the PC being on and the server running. I set up Windows Task Scheduler to start the server automatically so I could use the display without opening a terminal each time.

## Building the device

Getting the screen rotation right was part of making the swipe controls feel natural. Once the interface was working, I 3D-printed an enclosure so the display could sit on my desk.

## Development notes

I used ChatGPT to help write and debug the C++ and Python code. I chose the features, tested the interface on the hardware, configured the Windows startup task and printed the case.
