# Friday: An AI-Powered Voice Desktop Assistant

Friday is a low-cost desktop voice assistant built on an **ESP32**. It has animated OLED eyes, wakes when you say its name, answers open-ended spoken questions in a natural voice and shows the answer as text on the display. The heavy AI work runs on a small relay server on **Azure**, so the ESP32 (only ~520 KB RAM) just records, uploads and plays audio.

> Built at the National Institute of Technology, Patna.

<p align="center">
  <img src="docs/assembaled_front.jpeg" height="320" alt="Assembled Friday">
  <img src="docs/Answer.jpeg" height="320" alt="Eye expressions">
</p>

## Features

- **Wake word:** say "Friday" alone, or followed directly by a question
- **Push-to-talk:** hold the on-board BOOT button while speaking
- **Greeting:** says "Hello sir, how's your day?" on start-up (press EN to repeat)
- **Animated eyes:** idle, listening, thinking, happy and an offline notice, drawn on the ESP32's second core
- **Voice and text answers:** spoken through two speakers and shown on the OLED
- **Conversation memory:** follow-up questions work; memory clears after 10 minutes of silence
- **Portable:** runs from a 3.7 V Li-ion battery
- **Secure:** every request carries a secret device token; the AI key never leaves the server

## How it works

```
ESP32 (firmware)  ──plain HTTP + token──▶  Relay server (FastAPI, Azure VM)  ──▶  Groq
 eyes, mic, VAD,                           token check, wake-word check,          Whisper large-v3 (speech to text)
 record, play                              audio conversion + streaming           gpt-oss-120b (answers)
                                                                                  Orpheus (text to speech)
```

<p align="center"><img src="docs/Flow cahrt.png" height="560" alt="Flow chart"></p>

**Why a relay server?** An encrypted connection to the AI APIs needs tens of KB of RAM the ESP32 can't spare next to its audio buffer. The server also keeps the API key secret, converts audio for the ESP32, and lets you change the voice, model, personality or wake word without re-flashing.

## Hardware

| Qty | Component                     | Notes                           |
| --- | ----------------------------- | ------------------------------- |
| 1   | ESP32 dev board (38-pin)      | ESP32-WROOM-32                  |
| 1   | SSD1306 OLED                  | 0.96", 128x64, I2C              |
| 1   | INMP441 microphone            | I2S digital MEMS                |
| 1   | PAM8406 amplifier module      | stereo class-D, 5 V             |
| 2   | Speakers                      | 4 Ω, 2.5 W                      |
| 1   | LED + 220 Ω resistor          | listening indicator             |
| 1   | Li-ion cell + TP4056 + MT3608 | portable power (3.7 V to 5.0 V) |

### Wiring

| Module  | Pin                                                   | Connects to                  |
| ------- | ----------------------------------------------------- | ---------------------------- |
| INMP441 | VDD / GND / L/R                                       | 3V3 / GND / GND              |
| INMP441 | SCK / WS / SD                                         | GPIO32 / GPIO33 / GPIO35     |
| OLED    | VCC / GND / SDA / SCL                                 | 3V3 / GND / GPIO21 / GPIO22  |
| PAM8406 | +5V / GND / G in                                      | 5 V rail / GND / GND         |
| PAM8406 | L in + R in (joined)                                  | GPIO25 (DAC)                 |
| PAM8406 | L+ L- / R+ R-                                         | Left speaker / Right speaker |
| LED     | anode (via 220 Ω) / cathode                           | GPIO4 / GND                  |
| Battery | to TP4056 B+/B-, OUT to MT3608 IN, MT3608 OUT (5.0 V) | 5 V rail                     |

BOOT (GPIO0) is push-to-talk and EN restarts the board. See the full diagram below.

<p align="center"><img src="docs/circuit diagram.png" height="520" alt="Circuit diagram"></p>

**Precautions:** set the MT3608 to 5.0 V with a multimeter first; never put the battery on the ESP32 3V3 pin; never connect a speaker wire to ground (the PAM8406 output is bridged); join all grounds; a 1000 µF capacitor across the PAM8406 +5V/GND pins reduces supply noise.

## Repository layout

```
firmware/desktop_buddy/   ESP32 sketch (desktop_buddy.ino) + secrets.h.example
server/                   server.py, requirements.txt, setup.sh
docs/                     diagrams and photos
```

## Setup

### 1. Server (Ubuntu VM, e.g. Azure for Students)

1. Create a VM and open **inbound port 80** in its network rules.
2. Get a free API key from [Groq](https://console.groq.com) and accept the terms for the `canopylabs/orpheus-v1-english` model in the Groq console.
3. Copy the `server/` folder to the VM and run:
   ```bash
   bash setup.sh
   ```
   It installs the packages, asks for your Groq key, creates `.env`, and starts a `friday` systemd service on port 80. At the end it prints your **device token**.
4. Test in a browser: `http://<server-ip>/demo?token=<token>&q=Tell me a fun fact`
5. Logs: `journalctl -u friday -f`

### 2. Firmware (Arduino IDE 2)

1. Install the **ESP32 board package (core 3.x)** and the libraries **Adafruit SSD1306** and **Adafruit GFX**.
2. In `firmware/desktop_buddy/`, copy `secrets.h.example` to `secrets.h` and fill in your Wi-Fi name and password (2.4 GHz or phone hotspot), the server IP and the device token.
3. Select your ESP32 board, upload `desktop_buddy.ino`, and open the Serial Monitor at 115200 baud.

Keep one `.ino` per sketch folder. `secrets.h` and `.env` are git-ignored; never commit them.

## Usage

- Say **"Friday"**, then your question, or hold **BOOT** and speak.
- Press **EN** to restart; Friday greets you again.
- Open `http://<server-ip>/last.wav?token=<token>` to hear exactly what the microphone last sent (useful for debugging).

## Configuration (top of `server/server.py`)

| Setting     | Default               | Options                               |
| ----------- | --------------------- | ------------------------------------- |
| `LLM_MODEL` | `openai/gpt-oss-120b` | `openai/gpt-oss-20b` is faster        |
| `STT_MODEL` | `whisper-large-v3`    | `whisper-large-v3-turbo` is faster    |
| `VOICE`     | `troy`                | autumn, diana, hannah, austin, daniel |

## Troubleshooting

| Problem                         | Fix                                                                                          |
| ------------------------------- | -------------------------------------------------------------------------------------------- |
| "Didn't catch that"             | Check `/last.wav`; adjust the microphone gain/shift in the firmware; reduce background noise |
| Wi-Fi connects but server fails | Check port 80 is open in the VM network rules and the token matches                          |
| Garbled or noisy speaker        | Check amplifier wiring, add a 1000 µF capacitor on the 5 V rail, share one ground            |
| Orpheus returns HTTP 400        | Accept the model terms in the Groq console                                                   |
| Memory allocation errors        | Use the plain-HTTP server route (not HTTPS) from the ESP32                                   |

## Roadmap

- Local MP3 playback by voice ("Friday, play ...")
- Camera-based face recognition for personalized answers
- Smart-home control through the relay server
- Offline wake word

## Authors

Harsh, Kumar Sumit, Aryan and Harshit. Guided by Dr. Bhaskar Mondal, NIT Patna.

## License

Add a license of your choice (for example MIT) as `LICENSE`.
