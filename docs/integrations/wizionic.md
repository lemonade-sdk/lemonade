# Wizionic

Connect Lemonade to Wizionic to run a private AI workspace for chat, tools, Home Assistant control, and local media generation on your own hardware.

Wizionic is a local-first desktop app for Windows and Linux. It stores data encrypted on your devices, syncs peer-to-peer, and uses Lemonade for chat, vision, image generation and editing, speech-to-text, text-to-speech, and Omni multimodal collections.

- [Prerequisites](#prerequisites)
- [Install Wizionic](#install-wizionic)
- [Set up Lemonade in Wizionic](#set-up-lemonade-in-wizionic)
- [Choose models for each role](#choose-models-for-each-role)
- [Verify](#verify)
- [Optional: Home Assistant](#optional-home-assistant)
- [Troubleshooting](#troubleshooting)
- [See also](#see-also)

## Prerequisites

- Lemonade Server installed and running on `http://localhost:13305`. See the [install guide](../guide/install/README.md).
- Wizionic installed on Windows 10/11 or Linux. The setup wizard can install Lemonade for you.

## Install Wizionic

=== "Windows"

    Install from the [Microsoft Store](https://apps.microsoft.com/detail/9MX9NNG2FN2B). The Store app is signed and updates itself.

=== "Linux"

    ```bash
    curl -fsSL https://github.com/Wizionic/wizionic/releases/latest/download/install.sh | bash
    ```

## Set up Lemonade in Wizionic

Wizionic can install Lemonade during first-run setup, or connect to a server you already run.

### Use the setup wizard

1. Start Wizionic and open **Settings**.
2. Select **Run setup wizard**.
3. On the **Local AI** step, select **Lemonade**.
4. Keep **Install Lemonade and configure Wizionic to use it** selected, or choose **Configure Wizionic to use the existing Lemonade server**.
5. Select the models to download, then finish the wizard.

Wizionic installs and configures Lemonade on port `13305`, then imports the downloaded models.

### Connect an existing server

1. Open the **Lemonade** page from the top bar.
2. Set **Base URL** to `http://localhost:13305`. A `/v1` or `/api/v1` suffix is accepted.
3. If Lemonade runs with `LEMONADE_API_KEY`, enter the same value in **API key**.
4. Select **Save and Test**. Wizionic reports the server version and the loaded model.
5. Select **Refresh Models from Lemonade**.

![Wizionic Lemonade settings with the base URL, model list, and model editor](https://raw.githubusercontent.com/Wizionic/wizionic/main/wwwroot/screenshots/Lemonade.png)

The model list shows each model's roles: Chat, Tools, Vision, Image, Edit, TTS, STT, Embed, Rerank, and Omni. Select a model to change its label, context size, vision support, and tool support.

## Choose models for each role

Wizionic uses the roles Lemonade advertises. Download the models you need in Lemonade, refresh the list in Wizionic, then choose the defaults:

| Task | Where to configure | Example |
|------|--------------------|---------|
| Chat | Lemonade page: select a model and enable **Chat** | `Qwen3.5-35B-A3B-GGUF` |
| Image generation | **Settings → Model profiles → Image generation** | `SD-Turbo` |
| Image edit | **Settings → Model profiles → Image edit** | `Flux-2-Klein-4B` |
| Text-to-speech | **Settings → Model profiles → Text-to-speech** | `Kokoro` |
| Speech-to-text | **Settings → Model profiles → Speech-to-text** | `Whisper-Tiny` |

Omni collections appear with the **Omni** role. Wizionic extracts images and audio from their responses. Wizionic tools are disabled for Omni chat because the collection uses Lemonade's server-side tools.

## Verify

1. Open **Chat** and send a prompt. The reply comes from the selected Lemonade model.
2. Ask for an image, for example "generate an image of a red apple". Wizionic saves it to the gallery.
3. Attach an image and ask Wizionic to edit it.
4. Use the read-aloud control on a reply to hear the text-to-speech model.

## Optional: Home Assistant

Wizionic controls Home Assistant with natural language. On the **Home Assistant** page, enter the instance **Base URL** and a long-lived access token, then select **Test connection**. Enable the Home Assistant tool in **Tools** before asking the model to control devices. Lemonade does not need extra configuration for this.

## Troubleshooting

**Save and Test fails.** Confirm Lemonade is running and answers on `http://localhost:13305/v1/health`. Start it with `lemonade launch` or the Lemonade desktop app.

**No models appear.** Download a model in Lemonade, then select **Refresh Models from Lemonade**.

**The web app cannot reach Lemonade.** Browsers block `http://localhost` from HTTPS pages. On `https://wizionic.com`, allow the origin on the Lemonade host:

```powershell
[System.Environment]::SetEnvironmentVariable("LEMONADE_ALLOWED_ORIGINS","https://wizionic.com","User")
```

**Authentication fails.** Set `LEMONADE_API_KEY` on the server and enter the same value in Wizionic.

## See also

- [Wizionic README](https://github.com/Wizionic/wizionic#readme)
- [Lemonade OpenAI-compatible API](../api/openai.md)
