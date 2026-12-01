console.log("about to throw");
function f() { throw new RangeError("deliberate"); }
f();
