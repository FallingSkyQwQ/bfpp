"""BFPP Levenshtein source and validated binary stdin protocol.
Matches languages3 snapshot ca443ca143782de86288f1b285972c236e096e41.
Supports at most 63 ASCII strings, length <= 258, with at most one >255.
The latter ensures the shorter DP dimension is <=255 for every non-self pair.
"""
MAX_WORDS = 63
UPSTREAM_REVISION = "ca443ca143782de86288f1b285972c236e096e41"


def encode_input(words, verify=False):
    if len(words) > MAX_WORDS:
        raise ValueError("at most 63 strings are supported")
    encoded = [word.encode("ascii") for word in words]
    if any(len(word) > 258 or b"\0" in word for word in encoded):
        raise ValueError("strings must be ASCII, NUL-free, and at most 258 bytes")
    if sum(len(word) > 255 for word in encoded) > 1:
        raise ValueError("at most one string may exceed 255 bytes")
    output = f"{int(verify)} {len(words)}\n".encode()
    for word in encoded:
        output += f"{len(word) & 255} {len(word) >> 8}\n".encode() + word + b"\n"
    return output


def oracle(words):
    # Independent Python integers, not BFPP's two-byte arithmetic.
    result = []
    for i, left in enumerate(words):
        for j, right in enumerate(words):
            if i == j:
                continue
            if len(left) <= len(right): a, b = left, right
            else: a, b = right, left
            previous = list(range(len(a) + 1))
            for row_index, char in enumerate(b, 1):
                current = [row_index]
                for column, other in enumerate(a, 1):
                    current.append(min(previous[column] + 1, current[column - 1] + 1,
                                       previous[column - 1] + (other != char)))
                previous = current
            result.append(previous[-1])
    return result


def expected_output(distances):
    return f"times: {len(distances)}\nmin_distance: {min(distances) if distances else -1}\n".encode()


def generate_source():
    parts = ["""// Levenshtein: languages3's ordered all-pairs Wagner-Fischer benchmark.
// Generated dispatcher for 63 byte arrays; algorithm below is ordinary BFPP.
// stdin: verify count; then length_low length_high LF, raw string bytes LF.
// Constraints: ASCII, <=258 bytes, at most one >255. Distances use two bytes.
$length_low[63]; $length_high[63]; $tail0[63]; $tail1[63];
$short[256]; $long[256]; $long_tail[2];
$prev_low[256]; $prev_high[256]; $curr_low[256]; $curr_high[256];
$count[5]; $out_high; $minimum_low; $minimum_high; $found;
"""]
    parts += [f"$word{i}[256];\n" for i in range(MAX_WORDS)]
    parts.append("""
!store_byte($id,$index,$value,$page) {
    ? $page {
        ? !$index { $tail0[$id]=$value; } : { $tail1[$id]=$value; }
        ~ 0;
    }
""")
    parts += [f"    ? $id=={i} {{ $word{i}[$index]=$value; ~ 0; }}\n" for i in range(MAX_WORDS)]
    parts.append("    ~ 0;\n}\n\n!load_word($id,$target) {\n    $index=0; $high=$length_high[$id]; $low=$length_low[$id];\n")
    for i in range(MAX_WORDS):
        parts.append(f"""    ? $id=={i} {{
        # $high || $index<$low {{
            ? $target {{ $long[$index]=$word{i}[$index]; }}
            : {{ $short[$index]=$word{i}[$index]; }}
            $index+=1; ? !$index {{ ^; }}
        }}
        ? $target {{ $long_tail[0]=$tail0[$id]; $long_tail[1]=$tail1[$id]; }}
        ~ 0;
    }}
""")
    parts.append(r"""    ~ 0;
}

!increment_count() {
    $digit=0;
    # 1 {
        $count[$digit]+=1;
        ? $count[$digit]<10 { ^; }
        $count[$digit]=0; $digit+=1;
    }
}

!print_count() {
    $digit=4; $started=0;
    # 1 {
        ? $count[$digit] || $started || !$digit {
            &putint($count[$digit]); $started=1;
        }
        ? !$digit { ^; }
        $digit-=1;
    }
}

!distance($first,$second) {
    $a=$first; $b=$second; $temporary;
    ? $length_high[$a]>$length_high[$b] ||
      ($length_high[$a]==$length_high[$b] && $length_low[$a]>$length_low[$b]) {
        $temporary=$a; $a=$b; $b=$temporary;
    }
    $m=$length_low[$a]; $nlow=$length_low[$b]; $nhigh=$length_high[$b];
    &load_word($a,0); &load_word($b,1);
    $j=0;
    # 1 {
        $prev_low[$j]=$j; $prev_high[$j]=0;
        ? $j==$m { ^; }
        $j+=1;
    }
    $i=0; $ihigh=0; $rowlow; $rowhigh; $character;
    $column; $cost; $vlow; $vhigh; $otherlow; $otherhigh;
    // Every prefix distance is <= max(m,n). For n<=254, even +1 fits uint8.
    // This executes the same recurrence and row copies; no DP cells are skipped.
    ? !$nhigh && $nlow<255 {
        # $i<$nlow {
            $curr_low[0]=$i+1; $character=$long[$i]; $j=0;
            # $j<$m {
                $column=$j+1; $cost=$short[$j]!=$character;
                $vlow=$prev_low[$column]+1;
                $otherlow=$curr_low[$j]+1;
                ? $otherlow<$vlow { $vlow=$otherlow; }
                $otherlow=$prev_low[$j]+$cost;
                ? $otherlow<$vlow { $vlow=$otherlow; }
                $curr_low[$column]=$vlow; $j+=1;
            }
            $j=0;
            # 1 {
                $prev_low[$j]=$curr_low[$j];
                ? $j==$m { ^; }
                $j+=1;
            }
            $i+=1;
        }
        $out_high=0; ~ $prev_low[$m];
    }
    # $ihigh<$nhigh || ($ihigh==$nhigh && $i<$nlow) {
        $rowlow=$i+1; $rowhigh=$ihigh+($rowlow==0);
        $curr_low[0]=$rowlow; $curr_high[0]=$rowhigh;
        ? $ihigh { $character=$long_tail[$i]; } : { $character=$long[$i]; }
        $j=0;
        # $j<$m {
            $column=$j+1;
            $cost=$short[$j]!=$character;
            // Deletion: previous[column] + 1, with explicit byte carry.
            $vlow=$prev_low[$column]+1;
            $vhigh=$prev_high[$column]+($vlow==0);
            // Insertion: current[j] + 1.
            $otherlow=$curr_low[$j]+1;
            $otherhigh=$curr_high[$j]+($otherlow==0);
            ? $otherhigh<$vhigh || ($otherhigh==$vhigh && $otherlow<$vlow) {
                $vlow=$otherlow; $vhigh=$otherhigh;
            }
            // Substitution: previous[j] + cost; a carry requires cost == 1.
            $otherlow=$prev_low[$j]+$cost;
            $otherhigh=$prev_high[$j]+($cost && $otherlow==0);
            ? $otherhigh<$vhigh || ($otherhigh==$vhigh && $otherlow<$vlow) {
                $vlow=$otherlow; $vhigh=$otherhigh;
            }
            $curr_low[$column]=$vlow; $curr_high[$column]=$vhigh;
            $j+=1;
        }
        // Copy, rather than skip or shortcut rows, exactly as the reference.
        $j=0;
        # 1 {
            $prev_low[$j]=$curr_low[$j]; $prev_high[$j]=$curr_high[$j];
            ? $j==$m { ^; }
            $j+=1;
        }
        $i+=1; ? !$i { $ihigh+=1; }
    }
    $out_high=$prev_high[$m];
    ~ $prev_low[$m];
}

$verify=&readint(); $word_count=&readint();
$word=0; $position; $page; $value;
# $word<$word_count {
    $length_low[$word]=&readint(); $length_high[$word]=&readint();
    &getchar(); $position=0; $page=0;
    # $page<$length_high[$word] ||
      ($page==$length_high[$word] && $position<$length_low[$word]) {
        $value=&getchar(); &store_byte($word,$position,$value,$page);
        $position+=1; ? !$position { $page+=1; }
    }
    &getchar(); $word+=1;
}

$first=0; $second; $out_low;
# $first<$word_count {
    $second=0;
    # $second<$word_count {
        ? $first!=$second {
            $out_low=&distance($first,$second);
            // Verification mode emits every ordered pair, not used for timing.
            ? $verify { &putint($out_high); ." "; &putint($out_low); ."\n"; }
            ? !$found || $out_high<$minimum_high ||
              ($out_high==$minimum_high && $out_low<$minimum_low) {
                $minimum_low=$out_low; $minimum_high=$out_high; $found=1;
            }
            &increment_count();
        }
        $second+=1;
    }
    $first+=1;
}
."times: "; &print_count(); ."\nmin_distance: ";
? $found {
    @ $digit=0 -> 5 { $count[$digit]=0; }
    # $minimum_high || $minimum_low {
        &increment_count();
        ? !$minimum_low { $minimum_high-=1; }
        $minimum_low-=1;
    }
    &print_count();
} : { ."-1"; }
."\n";
""")
    return "".join(parts)
