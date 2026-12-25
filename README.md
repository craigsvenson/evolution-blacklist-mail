# Blacklist Mail for Evolution

A plugin for the [GNOME Evolution](https://gitlab.gnome.org/GNOME/evolution) mail
client. It adds two entries to the right-click menu of the message list and message body:

- **Mark as Blacklisted** sets the `$Blacklisted` keyword on the selected
  messages and moves them to the `Blacklisted` folder of their own account.
  The folder is created on first use.
- **Remove from Blacklist** clears the keyword and moves the messages from
  `Blacklisted` back to the account's Inbox. Messages you filed in another
  folder yourself stay there; only the keyword is cleared.

Only the entries which apply to the selection are shown.

## Blocked senders

*Mark as Blacklisted* also blocks the sender's exact address, in all accounts.
New unread messages from it are moved from the Inbox to `Blacklisted` as they
arrive, or the next time Evolution runs. *Remove from Blacklist* unblocks it.

- Your own addresses are never blocked.
- Unread messages received more than 10 minutes before the sender was blocked
  are left alone, as is anything already read, for example on a phone.

The list is in `~/.config/evolution/blacklist-mail/senders.txt`, one address per
line, followed by the time it was blocked. It can be edited by hand; an address
without a time also matches older unread messages.

## Install

Needs Evolution 3.56 or newer, installed from your distribution's packages, not
Flatpak.

1. Install the build tools and Evolution's development files. On Fedora:

       sudo dnf install evolution-devel cmake gcc git

   On Debian or Ubuntu (untested):

       sudo apt install evolution-dev cmake gcc pkg-config git

2. Download and build:

       git clone https://github.com/craigsvenson/evolution-blacklist-mail.git
       cd evolution-blacklist-mail
       cmake -S . -B build
       cmake --build build

3. Quit Evolution completely, then install:

       cmake --install build

4. Start Evolution and right-click a message. *Mark as Blacklisted* is at the
   bottom of the menu.

This installs for the current user only, below
`~/.local/share/evolution/modules`, and needs no root. To install for all users:

    cmake -S . -B build -DSYSTEM_INSTALL=ON
    cmake --build build
    sudo cmake --install build

The plugin can be turned off in Edit > Plugins > Blacklist Mail.

## Update

Quit Evolution, then run this in the downloaded folder:

    git pull
    cmake --build build
    cmake --install build

Rebuild the plugin after a major Evolution upgrade too.

## Uninstall

Quit Evolution, then run this in the downloaded folder, with `sudo` before `rm`
if installed for all users:

    xargs rm < build/install_manifest.txt

Your `Blacklisted` folders, the messages in them and the list of blocked senders
are kept.

## Limitations

- Tested with Evolution 3.60 on Fedora 44, with local and IMAP mail. Exchange
  accounts are untested.
- Some IMAP servers do not store custom keywords. There a message counts as
  blacklisted only while it is in the `Blacklisted` folder.
- Senders are matched by the address in the From header, which can be forged.
- The keyword is not shown in the message list.

## License

[LGPL-2.1-or-later](LICENSE)
