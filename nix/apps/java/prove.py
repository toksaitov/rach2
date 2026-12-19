#!/usr/bin/env python3
# Compile, run and inspect a local variable with the JDK selected for this
# project, and read a loopback stream as JetBrains rd does.
import os
import selectors
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def debug(directory):
    """Stop at the source line and read the value before continuing."""
    with subprocess.Popen(
        ["jdb", "Hello"], cwd=directory, stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
    ) as debugger, selectors.DefaultSelector() as reader:
        reader.register(debugger.stdout, selectors.EVENT_READ)

        def expect(marker):
            """Read the debugger's reply up to the prompt for the next command."""
            reply = bytearray()
            while marker not in reply:
                reader.select()
                chunk = os.read(debugger.stdout.fileno(), 4096)
                if not chunk:
                    raise AssertionError(f"debugger exited before {marker!r}")
                reply.extend(chunk)
            print(reply.decode(), end="", flush=True)
            return reply

        def send(command):
            """Type one debugger command."""
            debugger.stdin.write(command + b"\n")
            debugger.stdin.flush()

        try:
            expect(b"> ")
            send(b"stop at Hello:4")
            expect(b"> ")
            send(b"run")
            assert b"Breakpoint hit:" in expect(b"main[1] ")
            send(b"print answer")
            assert b"answer = 42" in expect(b"main[1] ")
            send(b"cont")
            assert b"42" in expect(b"The application exited\n")
            debugger.stdin.close()
        finally:
            if debugger.poll() is None:
                debugger.terminate()


def stream(directory):
    """Compile and run RdWire.java, which reads a loopback TCP stream through
    available() as JetBrains rd's socket wire does, and check every message."""
    shutil.copy(Path(__file__).resolve().with_name("RdWire.java"), directory)
    subprocess.run(["javac", "RdWire.java"], cwd=directory, check=True)
    done = subprocess.run(["java", "RdWire"], cwd=directory, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True, check=False)
    print(done.stdout, end="", flush=True)
    assert done.returncode == 0 and (done.stdout.splitlines() or [""])[-1].startswith("RDWIRE OK")


def main():
    """Run the same source under either selected Temurin release."""
    version = sys.argv[1]
    with tempfile.TemporaryDirectory(prefix="rach2-java.") as directory:
        Path(directory, "Hello.java").write_text(
            'public class Hello {\n'
            '    public static void main(String[] args) {\n'
            '        int answer = 42;\n'
            '        System.out.println(answer + ":" + System.getProperty("java.specification.version"));\n'
            '    }\n'
            '}\n',
            encoding="ascii",
        )
        subprocess.run(["java", "-version"], cwd=directory, check=True)
        subprocess.run(["javac", "-g", "Hello.java"], cwd=directory, check=True)
        assert subprocess.check_output(["java", "Hello"], cwd=directory) == f"42:{version}\n".encode()
        debug(directory)
        stream(directory)
    print(f"java-proof: {version}: compile, run and debug passed")


if __name__ == "__main__":
    main()
