"""I/O adapter for SynthOBS audience graphics. No OBS credentials required."""

from contextlib import contextmanager
from threading import Event, Thread


@contextmanager
def reader(port=8766):
    """Own a loopback NOAA reader. Bind before polling and release on exit.

    The immutable server.sample is also available to in-process operators.
    No OBS configuration or output operations are involved.
    """
    from .__main__ import local_server, poll

    with local_server(port) as server:
        stop = Event()
        worker = Thread(target=poll, args=(server, stop), daemon=True)
        http = Thread(target=server.serve_forever, args=(0.1,), daemon=True)
        http.start()
        try:
            worker.start()
            yield server
        finally:
            stop.set()
            server.shutdown()
            http.join()
            if worker.ident is not None:
                worker.join(9)  # normal request timeout is eight seconds
