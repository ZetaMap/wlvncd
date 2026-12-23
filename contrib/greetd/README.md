# With a real greeter

An experiment, not a finished alternative. Instead of drawing its own login screen, this version runs any [greetd](https://sr.ht/~kennylevinsen/greetd/) greeter (ReGreet, tuigreet...), or the one of SDDM with its themes, thanks to `sddm-bridge`.

wayvnc is started for each client and moved from the greeter to the session, so the connection is also kept. But:

- it needs a wayvnc that can be attached by file descriptor, which is only in its development version (0.11) for now;
- each client on the login screen runs a full compositor and greeter, so much more memory;
- it's less tested than the main version, and has no automatic test.

It uses the same names (`wlvncd.socket`, `/etc/wlvnc`...), so don't install both.
