import sys
print("before the error")
sys.stdout.flush()
def inner(x):
    return 10 // x
def outer():
    return inner(0)
outer()
