"""Fixed performance workloads; never replace cases based on candidate results."""
WORKLOADS = {
    "symbols-20000": ("run", "\n".join(f"$v{i}={i % 256};" for i in range(20000)) + "&putint($v19999);"),
    "functions-5000": ("run", "\n".join(f"!f{i}() {{ ~ {i % 256}; }}" for i in range(5000)) + "&putint(&f4999());"),
    "odd-transfer": ("exec", "@ $i=0 -> 200 { @ $j=0 -> 200 { +[--->+<]>[-]< } }"),
    "scalar-arithmetic": ("exec", "$x=0; @ $i=0 -> 200 { @ $j=0 -> 200 { @ $k=0 -> 20 { $x+=3; $x*=$j+1; } } } &putint($x);"),
    "scalar-heavy": ("exec", "$x=0; @ $i=0 -> 200 { @ $j=0 -> 200 { @ $k=0 -> 200 { $x+=3; $x*=$j+1; } } } &putint($x);"),
    "recursive-fib": ("exec", "!fib($n) { ? $n<2 { ~ $n; } : { ~ &fib($n-1)+&fib($n-2); } } @ $i=0 -> 8 { &putint(&fib(22)); }"),
    "literal-output-7.8MiB": ("exec", '@ $i=0 -> 200 { @ $j=0 -> 10 { ."' + "x" * 4096 + '"; } }'),
    "arrays": ("exec", "$a[200]; $x=0; @ $i=0 -> 200 { @ $j=0 -> 200 { @ $k=0 -> 20 { $a[$j]+=$i; $x+=$a[$j]; } } } &putint($x);"),
    "branches": ("exec", "$x=0; @ $i=0 -> 200 { @ $j=0 -> 200 { @ $k=0 -> 20 { ? $j<100 { $x+=3; } : { $x-=1; } } } } &putint($x);"),
    "calls": ("exec", "!f($x) { $a[8]; $a[0]=$x; ~ $a[0]+3; } $x=0; @ $i=0 -> 200 { @ $j=0 -> 200 { @ $k=0 -> 20 { $x=&f($x); } } } &putint($x);"),
    "large-frame": ("exec", "!f($x) { $a[4096]; ~ $a[4095]+$x+1; } $x=0; @ $i=0 -> 200 { @ $j=0 -> 200 { $x=&f($x); } } &putint($x);"),
    "short": ("run", '."hello";'),
    "large-bytecode": ("exec", '."' + "z" * 200000 + '";'),
}
COMPUTE = ("odd-transfer", "scalar-arithmetic", "scalar-heavy", "recursive-fib", "arrays", "branches", "calls")
