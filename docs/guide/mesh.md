# Use your models from any of your devices

Lemonade Nexus connects your devices into a private mesh, so a laptop or phone
can use a model that runs on another computer, such as a desktop with a larger
GPU. Traffic between devices is encrypted. The Nexus servers keep your device
list and help devices find each other; your models and chats stay on your
devices.

A device that runs Lemonade Server (`lemond`) is a **Lemonade server** in the
mesh. A device without it, such as a phone, is a **client**. Chat can run on
any Lemonade server in your mesh.

## Enable the mesh

1. Open the Lemonade App on the computer that runs Lemonade Server and go to
   **Settings > Accounts**.
2. Select **Enable Mesh**. Enter a device name; other devices in the mesh see
   this computer by that name.
3. Choose **Create account** for your first device. The app creates your
   network.
4. The device unlocks with its device key, which Lemonade keeps in your
   operating system's keystore. If this device registered a passkey earlier,
   verify with it instead: the Windows passkey dialog on Windows, a USB
   security key on macOS and Linux.

The title-bar control changes to **Mesh: <device name>**. The **Mesh network**
panel shows your devices, their online state and whether they connect directly
(**P2P**) or through a relay (**Relay**).

Do this on the computer itself, or from a browser on the same local network.
A remote server is set up through SSH port forwarding of its port (13305 by
default).

## Add a device with an invitation

On a device that is already in the mesh:

1. Open **Settings > Accounts** and select **Connect another device**.
2. Pick a role. **User** can connect and run inference. **Moderator** can also
   use MCP tools, manage models and jobs, and invite devices. An invitation
   grants at most your own permissions.
3. Select **Create invitation** and copy the 8-digit code or the full token.
   The invitation works once and expires after 10 minutes. Closing the dialog
   does not revoke it.

On the new device:

1. Open **Settings > Accounts**, select **Enable Mesh**, and choose
   **Join by invitation**.
2. Enter the code or token and a device name, then select **Enable Mesh**.

A device that already has its own network keeps it and joins the invited
network as a member. Use **Join another network** in the **Mesh network**
panel for that, and **Leave network** to leave it again.

## Chat on another device

In the Lemonade App, open the model picker in the chat composer. Each Lemonade
server in your mesh is a host with its own model list. Pick a model under the
device you want; the model loads and runs there, and the chat streams back to
you. **This device** returns to the local server. In **Settings > Accounts**,
**Run chat here** on a device row does the same.

No API key is needed unless that computer sets `LEMONADE_API_KEY`. Then enter
that key in the device's row in **Settings > Accounts**; it stays in this app
session.

## Use another device from the command line

`lemonade scan` lists the Lemonade servers of your mesh under **Nexus hosts**.
Pass a device's name or node id as `--host` to run any command against it:

```bash
lemonade scan --duration 1
lemonade --host "Gaming PC" list
lemonade --host "Gaming PC" launch pi --model Qwen3.5-35B-A3B-GGUF
```

The model loads and runs on that device. The requests go through this
computer's mesh port (`127.0.0.1:13306`), which names every reachable Lemonade
server as `https://<device>.<group>.lo.<base>:13306`. Any OpenAI-compatible
client can use that URL. See [Target a mesh device](cli.md#target-a-mesh-device).

## Manage devices and access

**Settings > Accounts** has a **Basic** and an **Advanced** view.

- **Devices** lists each device with its pills: **Server** or **Client**,
  **Admin**, and its connection state.
- Admins change a member's role (**User**, **Moderator**, **Administrator**)
  and which members can see or connect to each device. **Connect** access is
  required before a device can use a server.
- **Advanced** shows the group tree, lets you create and rename groups, move
  devices between groups, and shows the routes each role may call.
- **Mesh UDP port** fixes the mesh's UDP port, so a router mapping or a port
  forward stays valid across restarts. Leave it at 0 to let the system pick.
- **Disable Mesh** locks this device and disconnects it from the mesh; every
  app connected to this server loses the mesh until you enable it again.
- **Delete account** deletes the account, its network and every device in it.
  This cannot be undone.

The Lemonade tray on macOS and Linux offers **Unlock Nexus with my device
key** when the server waits for your key after a restart.

## Common messages

| Message | What to do |
| --- | --- |
| **Waiting for your device key from the Lemonade tray.** | Start the Lemonade tray as the signed-in user, or select **Unlock Nexus with my device key** in its menu. |
| **This device registered a passkey, which only the Lemonade desktop app can verify.** | Verify in the desktop app, or continue in the browser to switch this device to its device key. |
| **Set up this server through its local controller or SSH forwarding.** | You reached the server from another network. Enable it from the server's own computer, its local network, or an SSH tunnel to its port. |
| **This code is wrong, already used, or older than 10 minutes.** | Create a new invitation on a device that is in the mesh. |
| **The inviting device may not add devices.** | Ask an administrator of the network for an invitation. |
| **Could not reach the Nexus servers.** | Check this computer's internet connection and try again. The mesh stays enabled. |
| **That server requires an API key.** | Enter the key for that device in **Settings > Accounts**. |
| **Connecting to this device’s server…** | The mesh path to that device is still forming. Wait a few seconds; the list refreshes by itself. |
| **This device is not allowed to connect to that device.** | Ask an admin to grant your device **Connect** access on that device. |
| **Cannot reach that device's server through the mesh** | The device is offline or Lemonade Server is not running there. Check it on that device. |
| **The mesh is off on this device** (`lemonade scan`) | Enable the mesh in **Settings > Accounts** on this computer first. |
| **More than one device is named ...** (`lemonade --host`) | The message lists their node ids. Pass the node id of the one you want. |
| **The device ... is in your group but is offline, not a Lemonade server, or not one this device may connect to** (`lemonade --host`) | The message lists the devices that are reachable now. Use one of those names or node ids. |
| **This network was founded again** | The network's servers were rebuilt. Forget the old account in the app, then join again with a new invitation. |

## See also

- [Lemonade App](app/README.md)
- [CLI](cli.md)
- [Run Pi on another device of your mesh](../integrations/pi.md#use-case-3-run-the-model-on-another-device-of-your-mesh)
