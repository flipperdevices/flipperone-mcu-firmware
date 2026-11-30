"""Frame for the scripts in scripts/ that people run: arguments, log, errors, exit code.

    class Main(App):
        def init(self):
            self.add_device_arguments()
            self.parser.add_argument(...)

        def run(self):
            with self.device_session() as session:
                ...

    if __name__ == "__main__":
        sys.exit(Main()())

The help text is the script's module docstring. An error ends the script with its
message and exit code 1; --debug shows the debug log and the full traceback.
"""

import argparse
import logging
import sys

from .logic.device import DeviceSession
from .transport import ports
from .transport.serialport import SerialPort


class App:
    def __init__(self):
        module = sys.modules[type(self).__module__]
        self.parser = argparse.ArgumentParser(
            description=(module.__doc__ or "").strip(), formatter_class=argparse.RawDescriptionHelpFormatter
        )
        self.parser.add_argument("-d", "--debug", action="store_true", help="debug log and full tracebacks")
        self.logger = logging.getLogger(type(self).__module__)
        self.args = None
        self.init()

    def init(self):
        """Add the script's arguments to self.parser."""

    def run(self):
        """Do the work; return an exit code or None for 0."""
        raise NotImplementedError

    def add_device_arguments(self):
        self.parser.add_argument(
            "--port", help="MCU console serial port (default: the probe's MCU console, found by its USB serial)"
        )

    def device_session(self):
        """A DeviceSession on --port, or on the MCU console found on its own."""
        if self.args.port:
            return DeviceSession(open_port=lambda role: SerialPort(self.args.port, ports.baud("mcu")))
        return DeviceSession()

    def __call__(self, argv=None):
        self.args = self.parser.parse_args(argv)
        logging.basicConfig(
            level=logging.DEBUG if self.args.debug else logging.INFO,
            format="%(asctime)s [%(levelname)s] %(message)s",
            datefmt="%H:%M:%S",
        )
        try:
            return self.run() or 0
        except KeyboardInterrupt:
            return 130
        except Exception as error:
            if self.args.debug:
                raise
            self.logger.error("%s", error)
            return 1
