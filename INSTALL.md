# Installing Zotero for Kindle by hand

You need a jailbroken Kindle that runs scriptlets (see the [README](README.md#requirements)) and a USB cable.
This takes about five minutes.

## 1. Download

Download **[zotero-for-kindle.zip](https://github.com/ievlevpn/zotero-for-kindle/releases/latest/download/zotero-for-kindle.zip)**
and unzip it. You get two folders, `zotero` and `documents`.

## 2. Copy them onto the Kindle

Connect the Kindle by USB.

- **It shows up as a drive** (Windows, Linux, older Kindles on a Mac): open it.
- **It doesn't show up on a Mac** (newer Kindles, such as the Paperwhite 5 and the Scribe, use MTP): install
  [OpenMTP](https://openmtp.ganeshrvel.com) and open the Kindle there. Quit Android File Transfer and Image Capture
  first if they're running.

Copy both folders into the top level of the Kindle, next to its existing `documents` folder.
When asked, **merge** them: don't replace the Kindle's `documents` folder, only add `Zotero.sh` to it.

You end up with:

    Kindle/
      zotero/            the app
      documents/
        Zotero.sh        its launcher (other books stay as they were)

Eject the Kindle and unplug it.

## 3. Start it and sign in

Open the Kindle library and tap **Zotero**. It has a Zotero cover.

### Easiest: scan with your phone or computer (same Wi-Fi)

1. Scan the **QR code** on the Kindle with your phone — or type the short address shown below it (e.g. `http://192.168.1.42:8473`) into a browser on your computer and enter the 6-character code shown on the Kindle.
2. Tap **Create Zotero API Key** on that page. It opens [zotero.org/settings/keys/new](https://www.zotero.org/settings/keys/new?name=Kindle&library_access=1&write_access=1) with *Allow library access* and *Allow write access* pre-selected. Tap **Save Key** and paste the key back into the page.
3. If Zotero desktop syncs your PDFs with WebDAV (*Settings → Sync → File Syncing*), expand **Using WebDAV for PDFs** and paste your WebDAV URL, user and password. With Zotero storage (the default), leave it collapsed.
4. Tap **Connect Kindle**. Credentials are encrypted in your browser before leaving over local Wi-Fi, and the temporary setup page shuts down immediately once connected. Your Zotero user ID is fetched automatically.

> Use on home Wi-Fi or a personal hotspot. On campus or hotel Wi-Fi that blocks device-to-device connections, connect the Kindle to your phone's hotspot for a minute, or use one of the two options below.

### Or type the key on the Kindle

Tap **Type API key on Kindle**, enter an API key from [zotero.org/settings/keys/new](https://www.zotero.org/settings/keys/new?name=Kindle&library_access=1&write_access=1) (no user ID needed), optionally tick **Using WebDAV for PDFs**, and tap **Connect**. The first sync of a big library takes a few minutes.

### Or put the account in a file over USB

To set up offline before unplugging, you can generate `config.json` locally in your browser using [`docs/setup.html`](docs/setup.html), or save this as `zotero/config.json` on the Kindle before step 3:

Leave out the three `webdav` lines if you use Zotero storage. `userId` is optional for a first account (fetched automatically on connect; include `userId` when adding a second account or updating an existing account's key over USB).

```json
{
  "apiKey": "your API key",
  "webdavUrl": "https://dav.example.com/zotero/",
  "webdavUser": "your WebDAV user",
  "webdavPassword": "your WebDAV password"
}
```

For self-hosted WebDAV servers with a private CA or IP-direct TLS (where SNI is blocked), two optional fields are
also supported in `config.json` (and under *Custom TLS / IP-direct WebDAV* on the pairing page). They apply only to
WebDAV requests; `api.zotero.org` verification is never changed:

- `"webdavCaBundle"`: path on the Kindle to a PEM CA bundle or self-signed certificate (for example
  `"/mnt/us/zotero/webdav-ca.pem"`). Files placed directly in `zotero/` survive app updates.
- `"webdavPinnedPubkey"`: public key pin in libcurl format, e.g. `"sha256//<base64>"` (semicolon-separated hashes
  are accepted for key rotation). When `webdavUrl` uses an IP address literal, hostname/CN matching is skipped while
  certificate chain verification and public-key pinning remain enforced. To compute the pin from a certificate:
  `openssl x509 -in cert.pem -pubkey -noout | openssl pkey -pubin -outform der | openssl dgst -sha256 -binary | openssl enc -base64`
  and prefix the result with `sha256//`.

The app reads it at the next start and stores it in a protected place inside the Kindle's system storage. It then
deletes the file from the USB drive.

The same file works later too:

- **For an account already on the Kindle** (the same `userId`), it replaces that account's key and WebDAV details
  once Zotero confirms, with Wi-Fi on, that the key is that user's. Until then nothing changes and the file stays;
  a key of another user is not used.
- **For another Zotero user**, it adds an account (up to three; see [Accounts](README.md#accounts)). The account
  you have open stays open; the new one is in *Settings → Accounts* and on Home's account switch.
- **With three accounts already**, the file is left on the USB drive and nothing changes; the app says so. Remove
  an account in *Settings → Accounts* first.

### Forgot an account's PIN

Put a text file named `reset-pin.txt` into the `zotero` folder over USB, containing that account's Zotero API key,
then tap *Forgot PIN?* → *Check reset-pin.txt* on the PIN pad. See [Accounts](README.md#accounts).

## Updating

From 0.2.0 on, open *Settings → Check for updates* on the Kindle. The app shows what's new, downloads the update,
checks its signature and restarts into it. If the new version doesn't start, it goes back to the one you had.
The new version counts as started after a minute on screen (or when you quit it); if the Kindle is switched off or
restarted before that, it goes back too, and you can install the update again.

Before installing, the app backs up the account list and every account's library (not the downloaded books); if
the Kindle is short of space, only the open account's. A rollback puts them back.

From 0.1.0, or to update by hand: copy the new `zotero` and `documents` folders the same way, merging and replacing
files. Your library, downloads and accounts stay.

From 0.13.0 on, each account's data is in `zotero/accounts/<userID>/` (the app moves an older single library there
at its first start). Going back by hand to a version before 0.13.0 after that isn't supported: it would find no
library and ask to sign in again. (An update that doesn't start is still rolled back safely.)

## Uninstalling

Delete the `zotero` folder and `documents/Zotero.sh` (and `documents/Zotero-no-plugins.sh`, if an older version left it).

## If something goes wrong

- **No Zotero item in the library:** the jailbreak doesn't run scriptlets. Install the Universal Hotfix and restart the Kindle.
- **The app stops responding:** it closes itself within 15 seconds and returns to the Kindle home. Then start it
  again.
- **Anything else:** the log is in `zotero/log/zotero.log` on the USB drive. It never contains passwords or keys.
  Attach it to a [GitHub issue](https://github.com/ievlevpn/zotero-for-kindle/issues).
