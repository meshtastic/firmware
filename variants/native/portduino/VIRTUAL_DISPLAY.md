# Virtual display

`meshtasticd` can run BaseUI at any screen size with no hardware attached. You see the screen and press its buttons
through screen mirroring, from the Meshtastic app or the MCP server.

## 1. Pick a screen

Each env builds BaseUI the way one class of device does:

| Env                                                            | Draws like           | Typical size     |
| -------------------------------------------------------------- | -------------------- | ---------------- |
| `native`                                                       | mono OLED            | 128x64, 128x128  |
| `native-baseui-nrf52`                                          | mono OLED on nRF52   | 128x64, 128x128  |
| `native-baseui-tiny`                                           | tiny OLED (Unit C6L) | 64x48            |
| `native-baseui-color`, `native-baseui-color-nrf52`             | color TFT            | 320x240          |
| `native-baseui-color-small`, `native-baseui-color-small-nrf52` | small color TFT      | 160x80           |
| `native-baseui-eink`, `native-baseui-eink-nrf52`               | e-ink                | 250x122, 200x200 |
| `native-baseui-eink-small`                                     | small e-ink          | 128x80           |

Set `Width` and `Height` in [`virtual-display.yaml`](virtual-display.yaml), next to this file. The size takes effect on
restart; only a different env needs a rebuild.

## 2. Build and run

On Linux, from the firmware checkout:

```bash
ENV=native-baseui-nrf52
pio run -e $ENV
.pio/build/$ENV/meshtasticd -c variants/native/portduino/virtual-display.yaml -d ~/.virtual-display
```

On macOS or Windows (WSL), use Docker:

```bash
ENV=native-baseui-nrf52
docker build -t meshtastic-native-test -f Dockerfile.test .
docker run -it --name virtual-display -p 4403:4403 -v "$PWD:/src:ro" meshtastic-native-test bash -c "
  mkdir -p /tmp/fw && cd /tmp/fw &&
  find . -mindepth 1 -maxdepth 1 ! -name .pio -exec rm -rf {} + &&
  tar -C /src --exclude=./.pio -c . | tar -x &&
  pio run -e $ENV &&
  .pio/build/$ENV/meshtasticd -c variants/native/portduino/virtual-display.yaml"
```

The first build takes several minutes. After changing code or the size, stop it with Ctrl+C and run
`docker start -ai virtual-display`, which rebuilds only what changed. To switch envs, `docker rm virtual-display` first.

To build in the games, put `PLATFORMIO_BUILD_FLAGS=-DBASEUI_HAS_GAMES=1` in front of `pio run`.

## 3. See the screen

**Android or desktop app:** connect over the network to the computer's address, port 4403, then open
**Settings → Advanced → Debug Panel → Mirror** and turn mirroring on. The D-pad presses the node's buttons.

**iPhone, iPad or Mac app (2.7.27 or later):** on **Connect**, tap **Manual**, pick **TCP** and enter the computer's
address with port 4403, such as `192.168.1.20:4403`. Then open the connected node and tap **Device Screen** under
**Administration**. The buttons below the picture press the node's buttons.

**MCP server** ([meshtastic-mcp](https://github.com/meshtastic/meshtastic-mcp)): ask your agent for a screenshot, or to
press keys and capture each step. The tools it uses:

```python
capture_display(port="tcp://localhost:4403", scale=4)
send_input_event("RIGHT", port="tcp://localhost:4403")
```

A new node starts with a welcome message, then a region picker. Use the arrow keys and select.

If those tools are missing, set `MESHTASTIC_MCP_TOOLSETS=all`. If the capture is blank, the screen has timed out: capture
again with `wake="BACK"`.
