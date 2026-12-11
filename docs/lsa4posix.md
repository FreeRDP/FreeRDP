# lsa4posix — per-user LSA daemon for Remote Credential Guard

`lsa4posix` is a per-user daemon that provides the backend of the WinPR LSA
authentication-package API on non-Windows platforms. It lets FreeRDP use
[MS-CSSP] Remote Credential Guard (`/remoteGuard`) the same way it does on
Windows: the FreeRDP client talks to the daemon through the WinPR `Lsa*` client
API, and the daemon runs the CredSSP/TSSSP exchange and services the redirected
[MS-RDPEAR] Kerberos calls on the client's behalf. The FreeRDP process itself
holds no Kerberos TGT and no CredSSP key.

It is built with `-DWITH_LSA4POSIX=ON`, which also turns on the `rdpear` channel
it needs, and requires MIT Kerberos (`-DWITH_KRB5=ON`). It is MIT-only; Heimdal
is not supported.

When the daemon is not running, `/remoteGuard` behaves as in a build without
`WITH_LSA4POSIX`: the client authenticates with NLA and services the redirected
[MS-RDPEAR] calls in its own process. This fallback is built by default and can
be left out with `-DWITH_RDPEAR_INPROC_FALLBACK=OFF`; the redirected calls of
such a connection then fail.

## Running

The daemon is one process per user. It is installed into `CMAKE_INSTALL_LIBEXECDIR`
(e.g. `/usr/libexec`), as it is meant to be started by a service manager rather
than by the user. It always stays in the foreground: the systemd user service or
the launchd agent below runs it in the background, and so can the shell.

Manually, for a first look:

```
/usr/libexec/lsa4posix --debug
```

Options:

- `--socket PATH` — listen on `PATH` instead of the default location.
- `--ccache NAME` — use the Kerberos credential cache `NAME` (any krb5 cache
  name) as the daemon's own cache, see [Credentials](#credentials).
- `--debug` — raise every WinPR logger to `TRACE`.
- `--help` — print the options.

### Socket location

The client and daemon rendezvous on an `AF_UNIX` socket, chosen in this order:

1. `$LSA4POSIX_SOCKET`
2. `$XDG_RUNTIME_DIR/lsa4posix-<uid>/lsa.sock`
3. `$TMPDIR/lsa4posix-<uid>/lsa.sock` when `$XDG_RUNTIME_DIR` is not set
4. `/tmp/lsa4posix-<uid>/lsa.sock` when neither is set

The parent directory is created `0700` and owned by the invoking user; the
client verifies the owner and mode before connecting, and the daemon checks the
peer's uid (`SO_PEERCRED`, or `getpeereid` where that is not available) on every
connection and rejects any peer whose uid differs from its own. The threat model is the same as
`ssh-agent`: the socket is private to the user.

### systemd (user)

Install `packaging/lsa4posix.socket` and `packaging/lsa4posix.service` into
`~/.config/systemd/user/`, then enable socket activation:

```
systemctl --user enable --now lsa4posix.socket
```

The daemon is then started on demand on the first connection, with the listening
socket passed to it by systemd (the `LISTEN_FDS` protocol). It also runs
standalone (started by hand), binding its own socket, when not
socket-activated.

### macOS (launchd)

Install `packaging/com.freerdp.lsa4posix.plist` into `~/Library/LaunchAgents/`
and load it with `launchctl load`.

## Credentials

Remote Credential Guard forwards a Kerberos ticket from the user's credential
cache, so a **forwardable** TGT must be present before connecting:

```
kinit -f user@REALM
xfreerdp /v:<host> /remoteGuard /u:user /d:domain
```

The daemon uses the existing credential cache (`krb5_cc_default`, including KCM
and keyring caches) for single sign-on. If the TGT is not forwardable the logon
is refused; obtain one with `kinit -f`.

With an explicit password (`/p:` or `/from-stdin`) and no cached TGT for that
user, the daemon requests its own TGT in a private memory cache. Whether that
TGT is forwardable follows `krb5.conf`, as with `kinit`, so set

```
[libdefaults]
    forwardable = true
```

or the logon is refused the same way.

### The daemon's own credential cache

The daemon also has a credential cache of its own, separate from the user's
default cache: by default the file `krb5cc` in the private directory of the
socket (`FILE:$XDG_RUNTIME_DIR/lsa4posix-<uid>/krb5cc`), or the cache given with
`--ccache`. `lsa4posix-cli` fills it:

```
lsa4posix-cli logon user@REALM
xfreerdp /v:<host> /remoteGuard /u:user /d:domain
```

`lsa4posix-cli logon` asks for the password (or reads one line from stdin with
`--password-stdin`), gets a forwardable TGT into the daemon's cache and keeps the
NT hash of the password in the daemon's memory. The NT hash is never written to
disk; it is forgotten on `lsa4posix-cli logoff` and when the daemon exits, so
after a restart of the daemon only Kerberos is forwarded until the next logon.
`lsa4posix-cli status` shows the principal, the TGT's end time and whether the
daemon holds the NT hash; `lsa4posix-cli logoff` destroys the cache.

A connection without a password uses the daemon's cache when it holds a valid
TGT for the connecting user, and the user's default cache otherwise, so
`kinit -f` keeps working. The daemon never writes to the user's default cache.

### NTLM

Besides the Kerberos TGT, Remote Credential Guard can forward an NTLM
supplemental credential so the target can also authenticate the user with
NTLM. The daemon forwards it when it has the user's NT hash: with an explicit
password, or after `lsa4posix-cli logon` when the connection uses the daemon's
cache. A TGT from `kinit` alone forwards Kerberos only.

## Logging

The daemon logs under the `com.winpr.lsa4posix` WLog tag. Use `--debug` for
`TRACE`. Only identifiers, message types, lengths and statuses are logged;
secrets are zeroed after use.
