"""The serial port of a device on a USB cable, opened so that the device does not notice: no reset, one user at a time.

The USB-Serial-JTAG of an ESP32-S3 resets the chip on a certain order of the DTR and RTS lines (that is how esptool does it). The kernel raises both together when a port is opened, which is not that order; what
must not happen is somebody changing them one by one afterwards, as terminal programs and pyserial do. So the port is opened with plain calls and the two lines are never touched."""
import errno
import fcntl
import os
import select
import termios
import tty


class PortBusy(OSError):
    """Another program has the port (a monitor, a flash, another call)."""


class Port:
    STALL_S = 5.0                   # nothing was taken for this long: nobody reads the line on the device

    def __init__(self, path):
        self.path = path
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            try:
                fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)          # pyserial's exclusive open and esptool take the same lock
            except OSError as e:
                raise PortBusy(errno.EBUSY, "another program is using the port", path) from e
            tty.setraw(self.fd, termios.TCSANOW)
            attrs = termios.tcgetattr(self.fd)
            attrs[2] = (attrs[2] | termios.CLOCAL | termios.CREAD) & ~termios.HUPCL       # closing leaves DTR and RTS as they are
            termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        except BaseException:
            os.close(self.fd)
            raise

    def read(self, timeout):
        """What is there within `timeout` seconds; b"" when nothing came. OSError when the device went away (it restarted, sleeps, or the cable is out)."""
        if not select.select([self.fd], [], [], timeout)[0]:
            return b""
        try:
            data = os.read(self.fd, 65536)
        except BlockingIOError:
            return b""
        if not data:
            raise OSError(errno.ENODEV, "the device went away", self.path)
        return data

    def write(self, data):
        """TimeoutError when the device is there and takes nothing: the chip's USB port holds the line while no program on the device reads it. What is still queued is dropped, or closing the port would wait for
        it (30 s on Linux). Any other OSError: the device went away."""
        view = memoryview(data)
        while view:
            if not select.select([], [self.fd], [], self.STALL_S)[1]:
                termios.tcflush(self.fd, termios.TCOFLUSH)
                raise TimeoutError(errno.ETIMEDOUT, "the device does not take anything", self.path)
            view = view[os.write(self.fd, view):]

    def close(self):
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()
