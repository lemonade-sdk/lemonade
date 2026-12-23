# Wizionic

Wizionic (pronounced Wiz-eye-onic) is an open-source AI workspace with encrypted local P2P sync of user data, Home Assistant integration, and Lemonade integration for chat, speech, music, sound FX, image, video and 3D.

- [Demo Video](#demo-video)
- [Prerequisites](#prerequisites)
- [Install Wizionic](#install-wizionic)
- [Set up Lemonade in Wizionic](#set-up-lemonade-in-wizionic)
- [Choose models in the Lemonade profile](#choose-models-in-the-lemonade-profile)
- [Verify](#verify)
- [Optional: Home Assistant](#optional-home-assistant)
- [Troubleshooting](#troubleshooting)
- [See also](#see-also)

## Demo Video

[Watch the full demo on YouTube](https://www.youtube.com/watch?v=WQUjeN5s8UA)

<iframe width="560" height="315" src="https://www.youtube.com/embed/WQUjeN5s8UA" title="Wizionic + AMD Lemonade: Full Local Multimodal AI Demo" frameborder="0" allowfullscreen></iframe>

## Prerequisites

- Lemonade Server installed and running on `http://localhost:13305`. See the [install guide](../guide/install/README.md).
- Wizionic installed on Windows 10/11 or Linux. The setup wizard can install Lemonade for you from within the app.

## Install Wizionic

=== "Windows"

    Install from the [Microsoft Store](https://apps.microsoft.com/detail/9MX9NNG2FN2B).

=== "Linux"

    ```bash
    curl -fsSL https://github.com/Wizionic/wizionic/releases/latest/download/install.sh | bash
    ```

## Set up Lemonade in Wizionic

Wizionic can install Lemonade during first-run setup, or connect to a server you already run.

### Use the setup wizard

1. Start Wizionic and open **Settings**.
2. Select **Run setup wizard**.
3. Under **Lemonade**, keep **Install Lemonade and configure Wizionic to use it** selected. If Lemonade is already installed, the checkbox reads **Configure Wizionic to use the existing Lemonade server**.
4. Choose the models to pull. By default some smaller models are selected that will run on most computers.
5. Scroll down and select **Finish**.

![Wizionic setup wizard showing the Local AI step with Home Assistant and Lemonade options](https://raw.githubusercontent.com/Wizionic/wizionic/main/wwwroot/screenshots/LemonadeSetup.png)

Wizionic installs and configures Lemonade on port `13305`, then pulls the models.

### Connect an existing server

1. Open the **Lemonade** page from the top bar.
2. Set **Base URL** to `http://localhost:13305` or a local Lemonade server on your network.
3. If Lemonade runs with `LEMONADE_API_KEY`, enter the same value in **API key**.
4. Select **Save and Test**.

5. Select **Refresh Models from Lemonade**.

![Wizionic Lemonade settings showing the base URL, model list, and model editor](https://raw.githubusercontent.com/Wizionic/wizionic/main/wwwroot/screenshots/Lemonade.png)

The model list shows each model's roles: Chat, Tools, Vision, Image, Edit, TTS, STT, Audio, 3D, Video, Embed, Rerank, and Omni. Select a model to change its label, context size, vision support, and tool support.

## Choose models in the Lemonade profile

A model profile selects which model handles each modality. In **Settings → Chat & AI → Model profiles**, select the **Lemonade** profile or create one with **New**, set the models for each modality below, then select **Save profile**. Pick the profile at the top of the Chat model menu.

![Wizionic Lemonade profile showing model selections for chat, vision, image, 3D, music, sound effects, video, speech, and voice](https://raw.githubusercontent.com/Wizionic/wizionic/main/wwwroot/screenshots/lemonadeprofile.png)

| Profile Field | Example |
|---------------|---------|
| Routing (optional override) | `Wizionic3.5-0.8B-router-Q5_K_M` |
| Chat | `Mistral-5-Nano-95B-A7B-Loom` |
| Vision | None - only the chat model's vision |
| Image generation | `Flux-2-Klein-9B-GGUF` |
| Image edit | `Flux-2-Klein-9B-GGUF` |
| 3D model | `TRELLIS-3D` |
| Music | `ACE-Step-Music` |
| Sound effects | `MOSS-SoundEffect` |
| Video | `LTX-2.5-22B-Distilled-INT8-TheNoise` |
| Text-to-speech | `kokoro-v1` |
| Speech-to-text | `Whisper-Medium` |
| Voice | `af_bella` |

The **Voice** list includes selectable voices.

## Verify

1. Open **Chat**, select the **Lemonade** profile in the chat composer, then select the sparkle (**Profile supports**) button next to it.
![Profile supports menu showing Tools, image, 3D, video, music & SFX, TTS, and STT](https://raw.githubusercontent.com/Wizionic/wizionic/main/wwwroot/screenshots/ChatDialogModalities.png)

2. Ask a simple question in chat to verify you receive a response.
3. Use the sparkle (Profile supports) menu to edit an image, Generate music, sound effects, text to speech or other modalities the Lemonade profile supports.
4. Ask directly in Chat to generate videos or use the other modalities that the Lemonade profile supports.

![Wizionic Chat showing a generated video and a Home Assistant reply](https://raw.githubusercontent.com/Wizionic/wizionic/main/wwwroot/screenshots/Chat.png)


## Optional: Home Assistant

If you have a Home Assistant install, enable the Home Assistant tool in **Tools**. On the **Home Assistant** page, enter the **Base URL** and a long-lived access token, then select **Test connection**.

## Troubleshooting

**Save and Test fails.** Confirm Lemonade is running and answers on `http://localhost:13305/v1/health`. Start it with `lemond`, or open the installed Lemonade Server app on Windows. On Linux packages, run `sudo systemctl enable --now lemond`.

**No models appear.** Download a model in Lemonade Web UI or pull a model from a terminal, then select **Refresh Models from Lemonade**.

**A modality is unavailable.** Install a model that supports the modality in Lemonade, select **Refresh Models from Lemonade**, and choose it in the Lemonade profile.

**The web app (PWA) cannot reach Lemonade.** This applies only to the web app at wizionic.com, not the desktop app. Chrome asks for local network access before an HTTPS page can call `http://localhost`; select **Allow** when prompted. Safari blocks the request as mixed content before any server check, so the origin setting also cannot resolve it there. If Lemonade returns `403 Origin not allowed`, add the Wizionic origin to the running server:

```bash
lemonade config set allowed_origins="https://wizionic.com"
```

`allowed_origins` is the complete list; include any other origins you use, including the Lemonade web UI on your LAN (`http://192.168.1.50:13305`), because setting the list disables the automatic LAN origin access. The command targets `127.0.0.1:13305` by default; for a server on another machine, add `--host 192.168.1.50 --port 13305`. If the server sets `LEMONADE_ALLOWED_ORIGINS`, include its origins in the list and remove that environment variable so the list survives a restart. The origin setting resolves only CORS rejections.

**Authentication fails.** Set `LEMONADE_API_KEY` on the server and enter the same value in Wizionic.

## See also

- [Wizionic README](https://github.com/Wizionic/wizionic#readme)
- [Lemonade OpenAI-compatible API](../api/openai.md)
