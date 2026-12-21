// Prints the digests that src/Parsers/MetricsQL/GoCompat/tests/gtest_gocompat.cpp checks: for each function, a
// FNV-1a hash of its results over inputs that the test generates in the same way (SplitMix64), computed with the real
// Go standard library. Go's pure-Go math fuses multiply-adds on arm64, so run it with amd64 semantics, as VictoriaMetrics
// runs on amd64:
//
//	GOARCH=amd64 go build -o /tmp/vecgen ./vecgen && arch -x86_64 /tmp/vecgen   (macOS, Rosetta: no FMA)
//
// The FMA path of exp_amd64.s, which Rosetta can't run, is emulated by expEmu; the emulation of the other path is
// checked against math.Exp, and the FMA path against a value from an amd64 CPU with FMA.
// With -dump DIR it also writes each function's inputs and results, to find the first difference.
package main

import (
	"bufio"
	"flag"
	"fmt"
	"math"
	"math/rand"
	"os"
	"path/filepath"
	"slices"
	"sort"
	"strconv"
	"strings"
	"unicode"
	"unicode/utf8"
)

// ---- Emulation of exp_amd64.s, both paths (Go 1.26).

// ---- Emulation of exp_amd64.s, both paths.

func cvtsd2sl(x float64) int32 {
	r := math.RoundToEven(x)
	if r >= -2147483648 && r <= 2147483647 {
		return int32(r)
	}
	return math.MinInt32
}

func expEmu(x float64, fma bool) float64 {
	const (
		log2e    = 1.4426950408889634073599246810018920
		ln2u     = 0.69314718055966295651160180568695068359375
		ln2l     = 0.28235290563031577122588448175013436025525412068e-12
		overflow = 7.09782712893384e+02
		c0       = 0.5
		c8       = 1.0
		c16      = 2.0
		c24      = 1.6666666666666666667e-1
		c32      = 4.1666666666666666667e-2
		c40      = 8.3333333333333333333e-3
		c48      = 1.3888888888888888889e-3
		c56      = 1.9841269841269841270e-4
		c64      = 2.4801587301587301587e-5
	)
	bits := math.Float64bits(x)
	if bits&^(1<<63) >= 0x7FF0000000000000 {
		if bits == 0xFFF0000000000000 {
			return 0
		}
		return x
	}
	if x > overflow {
		return math.Inf(1)
	}
	e := cvtsd2sl(float64(log2e) * x)
	k := float64(e)
	x0 := x
	var x1 float64
	if !fma {
		x0 = float64(x0 - float64(ln2u*k))
		x0 = float64(x0 - float64(ln2l*k))
		x0 = x0 * 0.0625
		x1 = c64 * x0
		for _, c := range []float64{c56, c48, c40, c32, c24, c0} {
			x1 = float64(x1 + c)
			x1 = float64(x1 * x0)
		}
		x1 = x1 + c8
		x0 = x0 * x1
		for i := 0; i < 4; i++ {
			x1 = c16 + x0
			x0 = x0 * x1
		}
		x0 = x0 + c8
	} else {
		x0 = math.FMA(-k, ln2u, x0)
		x0 = math.FMA(-k, ln2l, x0)
		x0 = x0 * 0.0625
		x1 = c64
		for _, c := range []float64{c56, c48, c40, c32, c24, c0, c8} {
			x1 = math.FMA(x0, x1, c)
		}
		x0 = x0 * x1
		for i := 0; i < 3; i++ {
			x1 = x0 + c16
			x0 = x0 * x1
		}
		x1 = x0 + c16
		x0 = math.FMA(x1, x0, c8)
	}
	b := e + 0x3FF
	if b <= 0 {
		if b < -52 {
			return 0
		}
		b += 0x3FE
		x0 = x0 * math.Float64frombits(uint64(uint32(b))<<52)
		b = 1
	} else if b >= 0x7FF {
		return math.Inf(1)
	}
	return x0 * math.Float64frombits(uint64(uint32(b))<<52)
}

// ---- Copies of the pure-Go functions of src/math that call Exp, with Exp pluggable (Go 1.26).

func isOddInt(x float64) bool {
	if math.Abs(x) >= (1 << 53) {
		return false
	}
	xi, xf := math.Modf(x)
	return xf == 0 && int64(xi)&1 == 1
}

func powE(x, y float64, Exp func(float64) float64) float64 {
	switch {
	case y == 0 || x == 1:
		return 1
	case y == 1:
		return x
	case math.IsNaN(x) || math.IsNaN(y):
		return math.NaN()
	case x == 0:
		switch {
		case y < 0:
			if math.Signbit(x) && isOddInt(y) {
				return math.Inf(-1)
			}
			return math.Inf(1)
		case y > 0:
			if math.Signbit(x) && isOddInt(y) {
				return x
			}
			return 0
		}
	case math.IsInf(y, 0):
		switch {
		case x == -1:
			return 1
		case (math.Abs(x) < 1) == math.IsInf(y, 1):
			return 0
		default:
			return math.Inf(1)
		}
	case math.IsInf(x, 0):
		if math.IsInf(x, -1) {
			return powE(1/x, -y, Exp)
		}
		switch {
		case y < 0:
			return 0
		case y > 0:
			return math.Inf(1)
		}
	case y == 0.5:
		return math.Sqrt(x)
	case y == -0.5:
		return 1 / math.Sqrt(x)
	}
	yi, yf := math.Modf(math.Abs(y))
	if yf != 0 && x < 0 {
		return math.NaN()
	}
	if yi >= 1<<63 {
		switch {
		case x == -1:
			return 1
		case (math.Abs(x) < 1) == (y > 0):
			return 0
		default:
			return math.Inf(1)
		}
	}
	a1 := 1.0
	ae := 0
	if yf != 0 {
		if yf > 0.5 {
			yf--
			yi++
		}
		a1 = Exp(yf * math.Log(x))
	}
	x1, xe := math.Frexp(x)
	for i := int64(yi); i != 0; i >>= 1 {
		if xe < -1<<12 || 1<<12 < xe {
			ae += xe
			break
		}
		if i&1 == 1 {
			a1 *= x1
			ae += xe
		}
		x1 *= x1
		xe <<= 1
		if x1 < .5 {
			x1 += x1
			xe--
		}
	}
	if y < 0 {
		a1 = 1 / a1
		ae = -ae
	}
	return math.Ldexp(a1, ae)
}

func sinhE(x float64, Exp func(float64) float64) float64 {
	const (
		P0 = -0.6307673640497716991184787251e+6
		P1 = -0.8991272022039509355398013511e+5
		P2 = -0.2894211355989563807284660366e+4
		P3 = -0.2630563213397497062819489e+2
		Q0 = -0.6307673640497716991212077277e+6
		Q1 = 0.1521517378790019070696485176e+5
		Q2 = -0.173678953558233699533450911e+3
	)
	sign := false
	if x < 0 {
		x = -x
		sign = true
	}
	var temp float64
	switch {
	case x > 21:
		temp = Exp(x) * 0.5
	case x > 0.5:
		ex := Exp(x)
		temp = (ex - 1/ex) * 0.5
	default:
		sq := x * x
		temp = (((P3*sq+P2)*sq+P1)*sq + P0) * x
		temp = temp / (((sq+Q2)*sq+Q1)*sq + Q0)
	}
	if sign {
		temp = -temp
	}
	return temp
}

func coshE(x float64, Exp func(float64) float64) float64 {
	x = math.Abs(x)
	if x > 21 {
		return Exp(x) * 0.5
	}
	ex := Exp(x)
	return (ex + 1/ex) * 0.5
}

var tanhP = [...]float64{-9.64399179425052238628e-1, -9.92877231001918586564e1, -1.61468768441708447952e3}
var tanhQ = [...]float64{1.12811678491632931402e2, 2.23548839060100448583e3, 4.84406305325125486048e3}

func tanhE(x float64, Exp func(float64) float64) float64 {
	const MAXLOG = 8.8029691931113054295988e+01
	z := math.Abs(x)
	switch {
	case z > 0.5*MAXLOG:
		if x < 0 {
			return -1
		}
		return 1
	case z >= 0.625:
		s := Exp(2 * z)
		z = 1 - 2/(s+1)
		if x < 0 {
			z = -z
		}
	default:
		if x == 0 {
			return x
		}
		s := x * x
		z = x + x*s*((tanhP[0]*s+tanhP[1])*s+tanhP[2])/(((s+tanhQ[0])*s+tanhQ[1])*s+tanhQ[2])
	}
	return z
}

// ---- Inputs: SplitMix64, so that the C++ test generates the same ones.

type splitMix struct{ s uint64 }

func (r *splitMix) next() uint64 {
	r.s += 0x9E3779B97F4A7C15
	z := r.s
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9
	z = (z ^ (z >> 27)) * 0x94D049BB133111EB
	return z ^ (z >> 31)
}

func (r *splitMix) float64() float64 { return float64(r.next()>>11) * 0x1p-53 }
func (r *splitMix) intn(n int) int   { return int(r.next() % uint64(n)) }

func edgeFloats() []float64 {
	var v []float64
	add := func(f ...float64) { v = append(v, f...) }
	addBits := func(b ...uint64) {
		for _, x := range b {
			v = append(v, math.Float64frombits(x))
		}
	}
	add(0, math.Copysign(0, -1), 1, -1, 0.5, -0.5, 2, -2, 3, -3, 10, -10, 0.1, -0.1, 1.5, -1.5, 2.5, -2.5, 0.49999999999999994, 4503599627370495.5, 4503599627370496, 9007199254740993)
	add(math.Inf(1), math.Inf(-1), math.MaxFloat64, -math.MaxFloat64, math.SmallestNonzeroFloat64, -math.SmallestNonzeroFloat64)
	addBits(0x7FF8000000000001, 0xFFF8000000000000, 0x7FF0000000000002, 0x7FF8000000000000, 0xFFF0000000000001, 0x000FFFFFFFFFFFFF, 0x0010000000000000, 0x8010000000000000, 0x0000000000000003)
	add(709.78, 709.782712893384, 709.7827128933841, 709.79, 710, -708.39, -708.4, -744.4400719213812, -745.1332191019411, -745.2, -1075, -1e5, 1e5, -1e300, 1e300)
	add(math.Pi, math.Pi/2, math.Pi/4, 3*math.Pi/4, -math.Pi, 1<<29, 1<<29-1, 1<<30+0.5, 1e10, 1e18, 1e22, 1e100, 12345678.9)
	add(0.7071067811865476, 0.7071067811865475, 1.4142135623730951, 1.414213562373095, 0.7071067811865476*1024, 0.7071067811865476/1024)
	add(0.9995, 1.0262, 1.6882, 21, 21.000000000000004, 0.625, 0.6249999999999999, 44.014845965556525, 44.02, 1<<28, 1<<28+1, 1.0/(1<<28), 1.0/(1<<29), 1.0/(1<<54), 0.4142135623730950, -0.2928932188134524, 0.7, 0.66, 2.414213562373095)
	add(0.9999999999999999, 1.0000000000000002, -0.9999999999999999, 1e-300, 1e-310, 1e-320, 4.9e-324, 1e15, 1e16, 9.223372036854776e18, 1.8446744073709552e19)
	for i := -1080; i <= 1030; i += 7 {
		add(math.Ldexp(1, i), math.Ldexp(1.5, i), -math.Ldexp(1.25, i))
	}
	return v
}

func randomFloats(r *splitMix, n int) []float64 {
	v := make([]float64, 0, n)
	for i := 0; i < n; i++ {
		switch i % 6 {
		case 0:
			v = append(v, math.Float64frombits(r.next()))
		case 1:
			v = append(v, (r.float64()*2-1)*1000)
		case 2:
			v = append(v, r.float64()*2-1)
		case 3:
			m := r.float64() + 0.5
			e := r.intn(140) - 70
			s := float64(1 - 2*r.intn(2))
			v = append(v, math.Ldexp(m, e)*s)
		case 4:
			v = append(v, (r.float64()*2-1)*750)
		case 5:
			v = append(v, float64(r.intn(2001)-1000)/4)
		}
	}
	return v
}

// ---- Digests.

type digest struct {
	h uint64
	w *bufio.Writer
}

var (
	dumpDir string
	results []string
)

func newDigest(name string) *digest {
	d := &digest{h: 0xCBF29CE484222325}
	if dumpDir != "" {
		f, err := os.Create(filepath.Join(dumpDir, strings.ReplaceAll(name, "/", "_")+".txt"))
		if err != nil {
			panic(err)
		}
		d.w = bufio.NewWriter(f)
	}
	results = append(results, name)
	return d
}

func (d *digest) byte(b byte) { d.h = (d.h ^ uint64(b)) * 0x100000001B3 }

func (d *digest) u64(x uint64) {
	for i := 0; i < 8; i++ {
		d.byte(byte(x >> (8 * i)))
	}
	if d.w != nil {
		fmt.Fprintf(d.w, "%016X ", x)
	}
}

func (d *digest) f64(x float64) { d.u64(math.Float64bits(x)) }

// A result: every NaN counts as one value. The bits of a NaN made by arithmetic differ between CPUs (x86 sets the sign
// bit of its default NaN, ARM doesn't), and VictoriaMetrics never looks at them: it tests NaNs with math.IsNaN and
// writes them as "NaN". The one NaN whose bits matter, the staleness marker, is stored, never computed.
func (d *digest) val(x float64) {
	if math.IsNaN(x) {
		x = math.Float64frombits(0x7FF8000000000000)
	}
	d.f64(x)
}
func (d *digest) i64(x int64) { d.u64(uint64(x)) }

func (d *digest) str(s string) {
	d.u64(uint64(len(s)))
	for i := 0; i < len(s); i++ {
		d.byte(s[i])
	}
	if d.w != nil {
		fmt.Fprintf(d.w, "%q ", s)
	}
}

// Ends one input's record in the dump.
func (d *digest) end() {
	if d.w != nil {
		d.w.WriteByte('\n')
	}
}

func (d *digest) done() {
	results[len(results)-1] = fmt.Sprintf("    {\"%s\", 0x%016XULL},", results[len(results)-1], d.h)
	if d.w != nil {
		d.w.Flush()
	}
}

// ---- The functions.

func digestMath() {
	r := &splitMix{1}
	xs := append(edgeFloats(), randomFloats(r, 30000)...)
	for _, x := range xs {
		if math.Float64bits(expEmu(x, false)) != math.Float64bits(math.Exp(x)) {
			panic(fmt.Sprintf("expEmu(%v, false) = %v, math.Exp = %v", x, expEmu(x, false), math.Exp(x)))
		}
	}
	if got := expEmu(0.9995, true); got != 2.716923027273421 {
		panic(fmt.Sprintf("FMA emulation gives %v for exp(0.9995); an amd64 CPU with FMA gives 2.716923027273421", got))
	}
	expFMA := func(x float64) float64 { return expEmu(x, true) }
	one := map[string]func(float64) float64{
		"exp": math.Exp, "expfma": expFMA, "log": math.Log, "log2": math.Log2, "log10": math.Log10, "log1p": math.Log1p,
		"sin": math.Sin, "cos": math.Cos, "tan": math.Tan, "asin": math.Asin, "acos": math.Acos, "atan": math.Atan,
		"sinh": math.Sinh, "cosh": math.Cosh, "tanh": math.Tanh,
		"sinhfma": func(x float64) float64 { return sinhE(x, expFMA) },
		"coshfma": func(x float64) float64 { return coshE(x, expFMA) },
		"tanhfma": func(x float64) float64 { return tanhE(x, expFMA) },
		"asinh":   math.Asinh, "acosh": math.Acosh, "atanh": math.Atanh, "round": math.Round,
		// Direct calls, as in VictoriaMetrics: the compiler intrinsifies them, unlike calls through a func value.
		"sqrt":  func(x float64) float64 { return math.Sqrt(x) },
		"floor": func(x float64) float64 { return math.Floor(x) },
		"ceil":  func(x float64) float64 { return math.Ceil(x) },
		"trunc": func(x float64) float64 { return math.Trunc(x) },
	}
	names := make([]string, 0, len(one))
	for k := range one {
		names = append(names, k)
	}
	sort.Strings(names)
	for _, name := range names {
		d := newDigest("math/" + name)
		for _, x := range xs {
			d.f64(x)
			d.val(one[name](x))
			d.end()
		}
		d.done()
	}
	d := newDigest("math/modf_frexp")
	for _, x := range xs {
		i, fr := math.Modf(x)
		m, e := math.Frexp(x)
		d.val(i)
		d.val(fr)
		d.val(m)
		d.i64(int64(e))
		d.end()
	}
	d.done()
	d = newDigest("math/pow10")
	for n := -400; n <= 400; n++ {
		d.val(math.Pow10(n))
		d.end()
	}
	d.done()

	edges := edgeFloats()
	ys := []float64{0, math.Copysign(0, -1), 1, -1, 0.5, -0.5, 2, -2, 3, -3, 0.25, 1.3, -1.3, 2.5, 10, 100, 1e10, 1e300, -1e300, 53, 1 << 53, 1<<53 + 2, 1 << 63, math.Inf(1), math.Inf(-1), math.NaN(), 1.0 / 3, 7.5, -7.5, 4.9e-324, 1e-5}
	var pairs [][2]float64
	for _, x := range edges {
		for _, y := range ys {
			pairs = append(pairs, [2]float64{x, y})
		}
	}
	rnd := randomFloats(r, 20000)
	for i := 0; i+1 < len(rnd); i += 2 {
		pairs = append(pairs, [2]float64{rnd[i], rnd[i+1]})
		pairs = append(pairs, [2]float64{math.Abs(rnd[i]), math.Mod(rnd[i+1], 50)})
	}
	two := map[string]func(float64, float64) float64{
		"pow": math.Pow, "powfma": func(x, y float64) float64 { return powE(x, y, expFMA) },
		"atan2": math.Atan2, "mod": math.Mod, "max": math.Max, "min": math.Min,
	}
	names = names[:0]
	for k := range two {
		names = append(names, k)
	}
	sort.Strings(names)
	for _, name := range names {
		d := newDigest("math/" + name)
		for _, p := range pairs {
			d.f64(p[0])
			d.f64(p[1])
			d.val(two[name](p[0], p[1]))
			d.end()
		}
		d.done()
	}
	d = newDigest("math/ldexp")
	for _, x := range edges {
		for _, e := range []int{0, 1, -1, 52, -52, 1023, -1022, -1074, -1075, -1076, 1024, 2000, -2000} {
			d.val(math.Ldexp(x, e))
			d.end()
		}
	}
	for i := 0; i < 10000; i++ {
		e := r.intn(4400) - 2200
		d.val(math.Ldexp(rnd[i], e))
		d.end()
	}
	d.done()
}

//go:noinline
func convs(d *digest, f float64) {
	d.i64(int64(f))
	d.i64(int64(int32(f)))
	d.i64(int64(int16(f)))
	d.i64(int64(int8(f)))
	d.u64(uint64(f))
	d.u64(uint64(uint32(f)))
	d.u64(uint64(uint16(f)))
	d.u64(uint64(uint8(f)))
}

func digestConv() {
	r := &splitMix{2}
	xs := append(edgeFloats(), randomFloats(r, 30000)...)
	for _, b := range []float64{1 << 7, 1 << 8, 1 << 15, 1 << 16, 1 << 31, 1 << 32, 1 << 63, 1 << 64} {
		for _, o := range []float64{-1.5, -1, -0.5, 0, 0.5, 1, 1.5} {
			xs = append(xs, b+o, -b+o)
		}
	}
	d := newDigest("conv/float_to_int")
	for _, x := range xs {
		d.f64(x)
		convs(d, x)
		d.end()
	}
	d.done()
	d = newDigest("conv/int_to_float")
	for i := 0; i < 20000; i++ {
		u := r.next()
		u >>= uint(r.intn(64))
		d.f64(float64(u))
		d.f64(float64(int64(u)))
		d.end()
	}
	d.done()
}

type idxVal struct {
	v   float64
	key int
	idx int
}

type byV []idxVal

func (b byV) Len() int           { return len(b) }
func (b byV) Less(i, j int) bool { return b[i].v < b[j].v }
func (b byV) Swap(i, j int)      { b[i], b[j] = b[j], b[i] }

func digestSort() {
	r := &splitMix{3}
	runs := []string{"slice_lt", "slice_nanfirst", "slice_key", "stable_lt", "stable_key", "sortsort_lt", "sortstable_lt", "slicesfunc_lt", "float64s"}
	ds := map[string]*digest{}
	for _, name := range runs {
		ds[name] = newDigest("sort/" + name)
	}
	sizes := []int{0, 1, 2, 3, 5, 8, 12, 13, 20, 21, 40, 49, 50, 51, 64, 100, 127, 128, 200, 333, 500, 1000, 1500, 3000}
	for _, n := range sizes {
		for pattern := 0; pattern < 8; pattern++ {
			a := make([]idxVal, n)
			for i := range a {
				var v float64
				switch pattern {
				case 0:
					v = r.float64()
				case 1:
					v = float64(r.intn(5))
				case 2:
					v = float64(i)
				case 3:
					v = float64(n - i)
				case 4:
					switch r.intn(4) {
					case 0:
						v = math.NaN()
					case 1:
						v = math.Copysign(0, -1)
					case 2:
						v = 0
					default:
						v = float64(r.intn(10))
					}
				case 5:
					v = float64(i)
					if r.intn(10) == 0 {
						v = float64(r.intn(n + 1))
					}
				case 6:
					v = float64(min(i, n-i))
				case 7:
					v = float64(r.intn(3)) + float64(i%2)*0.5
				}
				a[i] = idxVal{v: v, key: int(math.Float64bits(v) % 7), idx: i}
			}
			run := func(name string, sorter func(b []idxVal)) {
				b := slices.Clone(a)
				sorter(b)
				for i := range b {
					ds[name].i64(int64(b[i].idx))
				}
				ds[name].end()
			}
			// VictoriaMetrics' comparators: `a < b` (NaNs break strict weak ordering), and NaN-first `cmp.Less`.
			run("slice_lt", func(b []idxVal) { sort.Slice(b, func(i, j int) bool { return b[i].v < b[j].v }) })
			run("slice_nanfirst", func(b []idxVal) {
				sort.Slice(b, func(i, j int) bool { return b[i].v < b[j].v || (math.IsNaN(b[i].v) && !math.IsNaN(b[j].v)) })
			})
			run("slice_key", func(b []idxVal) { sort.Slice(b, func(i, j int) bool { return b[i].key < b[j].key }) })
			run("stable_lt", func(b []idxVal) { sort.SliceStable(b, func(i, j int) bool { return b[i].v < b[j].v }) })
			run("stable_key", func(b []idxVal) { sort.SliceStable(b, func(i, j int) bool { return b[i].key < b[j].key }) })
			run("sortsort_lt", func(b []idxVal) { sort.Sort(byV(b)) })
			run("sortstable_lt", func(b []idxVal) { sort.Stable(byV(b)) })
			run("slicesfunc_lt", func(b []idxVal) {
				slices.SortFunc(b, func(x, y idxVal) int {
					if x.v < y.v {
						return -1
					}
					if x.v > y.v {
						return 1
					}
					return 0
				})
			})
			// sort.Float64s = slices.Sort: the resulting bits show the order (NaN payloads, ±0).
			fl := make([]float64, n)
			for i := range a {
				fl[i] = a[i].v
				if math.IsNaN(fl[i]) {
					fl[i] = math.Float64frombits(0x7FF8000000000000 | uint64(i+1))
				}
			}
			sort.Float64s(fl)
			for _, f := range fl {
				ds["float64s"].f64(f)
			}
			ds["float64s"].end()
		}
	}
	// Each digest ends where the next one starts in `results`, so close them in order.
	for _, name := range runs {
		for i, s := range results {
			if s == "sort/"+name {
				results[i] = fmt.Sprintf("    {\"%s\", 0x%016XULL},", s, ds[name].h)
			}
		}
		if ds[name].w != nil {
			ds[name].w.Flush()
		}
	}
}

func digestUnicode() {
	d := newDigest("unicode/runes")
	for c := rune(0); c <= unicode.MaxRune+16; c++ {
		flags := 0
		if unicode.IsLetter(c) {
			flags |= 1
		}
		if unicode.IsPrint(c) {
			flags |= 2
		}
		if utf8.ValidRune(c) {
			flags |= 4
		}
		d.i64(int64(unicode.ToLower(c)))
		d.i64(int64(unicode.ToUpper(c)))
		d.i64(int64(unicode.SimpleFold(c)))
		d.i64(int64(flags))
		d.end()
	}
	d.done()

	r := &splitMix{4}
	pieces := []string{"a", "Z", "k", "K", "s", "S", "K", "ſ", "ß", "ẞ", "İ", "ı", "İ", "Σ", "σ", "ς", "Ǆ", "ǅ", "ǆ", "ꙋ", "\U00010400", "\U00010428", "\xff", "\xc0\x80", "\xed\xa0\x80", "\xe2\x82", "\xf4\x90\x80\x80", "�", "é", "É", "_", "1", " ", "\x00", "ﬀ", "Ω", "ω", "Ω"}
	d = newDigest("unicode/strings")
	for i := 0; i < 30000; i++ {
		var b strings.Builder
		n := r.intn(8)
		for j := 0; j < n; j++ {
			b.WriteString(pieces[r.intn(len(pieces))])
		}
		s := b.String()
		var b2 strings.Builder
		for j := 0; j < n; j++ {
			b2.WriteString(pieces[r.intn(len(pieces))])
		}
		t := b2.String()
		if i%3 == 0 {
			t = strings.ToUpper(s)
		} else if i%3 == 1 {
			t = strings.ToLower(s)
		}
		eq := int64(0)
		if strings.EqualFold(s, t) {
			eq = 1
		}
		c, size := utf8.DecodeRuneInString(s)
		d.str(s)
		d.str(strings.ToLower(s))
		d.str(strings.ToUpper(s))
		d.i64(eq)
		d.i64(int64(c))
		d.i64(int64(size))
		d.end()
	}
	d.done()
}

func digestRand() {
	d := newDigest("rand/sequences")
	for _, seed := range []int64{0, 1, -1, 42, 20261126, 1 << 40, math.MaxInt64, math.MinInt64} {
		r := rand.New(rand.NewSource(seed))
		for i := 0; i < 2000; i++ {
			d.i64(r.Int63())
			d.u64(uint64(r.Uint32()))
			d.u64(r.Uint64())
			d.i64(int64(r.Int31()))
			d.f64(r.Float64())
			d.val(r.NormFloat64())
			d.val(r.ExpFloat64())
			d.end()
		}
	}
	d.done()
}

func errCode(err error) int64 {
	if err == nil {
		return 0
	}
	if err.(*strconv.NumError).Err == strconv.ErrRange {
		return 2
	}
	return 1
}

func digestStrconv() {
	r := &splitMix{5}
	xs := append(edgeFloats(), randomFloats(r, 20000)...)
	formats := []struct {
		f    byte
		prec int
	}{{'g', -1}, {'e', -1}, {'f', -1}, {'e', 3}, {'f', 2}, {'g', 17}, {'G', 5}, {'E', 0}}
	d := newDigest("strconv/format_float")
	for _, x := range xs {
		for _, f := range formats {
			d.str(strconv.FormatFloat(x, f.f, f.prec, 64))
		}
		d.end()
	}
	d.done()
	d = newDigest("strconv/parse_float")
	syntax := []string{"", "0", "-0", "+1", "1_000", "0x1p-2", "0x1.8p1", "0X1P+3", "1e", "1e+", ".5", "5.", ".", "inf", "+Inf",
		"-infinity", "nan", "NaN", "1e400", "-1e400", "1e-400", "4.9e-324", "2.4703282292062328e-324", "0x_1p0", "1__0", "_1", "1_",
		"0b101", "0o17", "1.7976931348623159e308", "9007199254740993", " 1", "1 ", "0x", "0x.8p1", "1p1", "0x1p", "+-1", "\u0661"}
	inputs := slices.Clone(syntax)
	for _, x := range xs {
		inputs = append(inputs, strconv.FormatFloat(x, 'g', -1, 64), strconv.FormatFloat(x, 'e', 20, 64))
	}
	for _, s := range inputs {
		v, err := strconv.ParseFloat(s, 64)
		d.str(s)
		d.val(v)
		d.i64(errCode(err))
		d.end()
	}
	d.done()
}

func main() {
	flag.StringVar(&dumpDir, "dump", "", "also write each function's inputs and results into this directory")
	flag.Parse()
	digestMath()
	digestConv()
	digestSort()
	digestUnicode()
	digestStrconv()
	digestRand()
	fmt.Println("/// BEGIN GENERATED by utils/metricsql-reference/gocompat/vecgen")
	fmt.Println("constexpr UInt64 edge_bits[] = {")
	edges := edgeFloats()
	for i := 0; i < len(edges); i += 4 {
		line := "   "
		for _, e := range edges[i:min(i+4, len(edges))] {
			line += fmt.Sprintf(" 0x%016XULL,", math.Float64bits(e))
		}
		fmt.Println(line)
	}
	fmt.Println("};")
	fmt.Println("constexpr std::pair<std::string_view, UInt64> expected_digests[] = {")
	for _, s := range results {
		fmt.Println(s)
	}
	fmt.Println("};")
	fmt.Println("/// END GENERATED")
}
