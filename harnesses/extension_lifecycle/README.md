# Optional extension lifecycle proposal

This host example exercises a candidate SDK contract for NanoApps #18. A
counter subscribes to three events and checks that it stops receiving them
after detach. From the repository root:

```sh
cc -std=c11 -Wall -Wextra -Werror -UNDEBUG -Isdk harnesses/extension_lifecycle/test.c -o /tmp/hb-ext-test
/tmp/hb-ext-test
```

The host owns one optional slot and delivers events synchronously on its UI
context. Before-app-launch indicates an accepted launch attempt; loading the
app may still fail. Home-return indicates a navigation event. Catalog-refreshed
indicates a completed refresh and can be used to invalidate disk-backed
caches. Refresh alone cannot determine whether a physical USB disconnect
occurred.

The owner attaches after initialization succeeds, detaches before releasing
the observer's code or context, and separately cancels any work queued by the
observer itself. A busy detach or nested send must be deferred. A successful
detach is idempotent. The example simulates the event producer; wiring a host
and testing actual event ordering are follow-up work.
