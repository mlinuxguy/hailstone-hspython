"""A small Python macro for Hailstone.

Run it from the client:  /python run hello
or:                      /python run hello.py arg1 arg2

The macro runs on its own thread. mq.delay(ms) gives the tick back to the client and sleeps;
mq.doevents() takes a tick and runs the handlers registered with mq.register_event().
"""
import mq

print("hello from a Python macro", flush=True)
mq.echo("hello from a Python macro")
mq.echo("args: " + mq.script_args())

def on_chat(line):
    mq.echo("hello.py saw chat: " + line)

mq.register_event("hello_chat", "chat", "", on_chat)

for i in range(3):
    mq.echo("tick %d, gamestate=%d" % (i, mq.gamestate()))
    mq.cmd("/echo mq.cmd works")
    mq.delay(100)
    mq.doevents()

mq.echo("bye from Python")
