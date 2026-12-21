// Generates the Unicode tables of src/Parsers/MetricsQL/GoCompat/Unicode.cpp from Go's unicode package.
package main

import (
	"fmt"
	"os"
	"strings"
	"unicode"
)

func ranges(pred func(r rune) bool) [][2]rune {
	var out [][2]rune
	for r := rune(0); r <= unicode.MaxRune; r++ {
		if !pred(r) {
			continue
		}
		if n := len(out); n > 0 && out[n-1][1] == r-1 {
			out[n-1][1] = r
		} else {
			out = append(out, [2]rune{r, r})
		}
	}
	return out
}

func main() {
	var b strings.Builder
	fmt.Fprintf(&b, "/// Generated from Go %s `unicode` (Unicode %s) by `utils/metricsql-reference/gocompat/unigen`.\n", "1.26", unicode.Version)
	fmt.Fprintf(&b, "struct CaseRange { char32_t lo; char32_t hi; Int32 delta[3]; };\n")
	fmt.Fprintf(&b, "constexpr CaseRange case_ranges[] = {\n")
	for _, cr := range unicode.CaseRanges {
		fmt.Fprintf(&b, "    {0x%04X, 0x%04X, {%d, %d, %d}},\n", cr.Lo, cr.Hi, cr.Delta[0], cr.Delta[1], cr.Delta[2])
	}
	fmt.Fprintf(&b, "};\n\n")
	// caseOrbit: the runes whose SimpleFold is not the default rule.
	fmt.Fprintf(&b, "struct FoldPair { char32_t from; char32_t to; };\nconstexpr FoldPair case_orbit[] = {\n")
	n := 0
	for r := rune(0); r <= unicode.MaxRune; r++ {
		def := unicode.ToUpper(r)
		if l := unicode.ToLower(r); l != r {
			def = l
		}
		if f := unicode.SimpleFold(r); f != def {
			fmt.Fprintf(&b, "    {0x%04X, 0x%04X},\n", r, f)
			n++
		}
	}
	fmt.Fprintf(&b, "};\n\n")
	emit := func(name string, rs [][2]rune) {
		fmt.Fprintf(&b, "constexpr std::pair<char32_t, char32_t> %s[] = {\n", name)
		for i, r := range rs {
			if i%6 == 0 {
				b.WriteString("    ")
			}
			fmt.Fprintf(&b, "{0x%X, 0x%X},", r[0], r[1])
			if i%6 == 5 || i == len(rs)-1 {
				b.WriteString("\n")
			} else {
				b.WriteString(" ")
			}
		}
		fmt.Fprintf(&b, "};\n\n")
	}
	emit("letter_ranges", ranges(unicode.IsLetter))
	emit("print_ranges", ranges(unicode.IsPrint))
	if err := os.WriteFile(os.Args[1], []byte(b.String()), 0o644); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fmt.Fprintln(os.Stderr, "case_ranges", len(unicode.CaseRanges), "orbit", n, "letter", len(ranges(unicode.IsLetter)), "print", len(ranges(unicode.IsPrint)))
}
