# Websocket Notification Server

This directory contains a simple Websocket server which can connect to
a GSP built with libxayagame.  It uses the `waitforchange` RPC method
to poll the GSP for updates, and pushes notifications to all connected
clients whenever a new best block is found.

Install the dependencies from `requirements.txt` before running the server:

```
pip3 install -r requirements.txt
```

## Options

See `--help` for the full list of options.  Two are worth knowing about:

- `--rpc_timeout_ms`: timeout for RPC calls to the GSP.  It must be
  longer than the GSP's own waitforchange timeout
  (`--xaya_waitforchange_timeout_ms`, 5000 by default), and should be
  generous: the GSP can be busy for a while.
- `--retry_ms`: time to wait before retrying after an error.  RPC
  timeouts are retried immediately and do not use this.

## Shutdown

The server shuts down gracefully on `SIGINT` (Ctrl-C) and `SIGTERM` (the
latter also works when the process runs as PID 1, e.g. in Docker).  The
daemon stops in under 10 seconds, even if the GSP is unavailable or
unresponsive; a client that has stopped reading can delay this until
websockets' keepalive drops it.
