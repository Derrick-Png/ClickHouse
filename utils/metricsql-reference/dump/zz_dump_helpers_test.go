//go:build dump

// Dump helpers for gen_pure_dump.py output (utils/metricsql-reference/dump). Not part of VictoriaMetrics.

package promql

import (
	"fmt"
	"math"
	"os"
	"reflect"
	"strconv"
	"sync"
	"testing"
)

// dumpValue converts v to JSON-friendly data: floats become Go 'g' strings ("NaN", "+Inf"), byte slices strings,
// structs maps of their exported fields, pointers their targets.
func dumpValue(v reflect.Value) any {
	switch v.Kind() {
	case reflect.Float64, reflect.Float32:
		return strconv.FormatFloat(v.Float(), 'g', -1, 64)
	case reflect.Int, reflect.Int64, reflect.Int32, reflect.Uint, reflect.Uint64, reflect.Uint32:
		return v.Interface()
	case reflect.Bool, reflect.String:
		return v.Interface()
	case reflect.Slice:
		if v.IsNil() {
			return nil
		}
		if v.Type().Elem().Kind() == reflect.Uint8 {
			return string(v.Bytes())
		}
		fallthrough
	case reflect.Array:
		res := make([]any, v.Len())
		for i := range v.Len() {
			res[i] = dumpValue(v.Index(i))
		}
		return res
	case reflect.Pointer, reflect.Interface:
		if v.IsNil() {
			return nil
		}
		return dumpValue(v.Elem())
	case reflect.Struct:
		res := map[string]any{}
		for i := range v.NumField() {
			f := v.Type().Field(i)
			if f.IsExported() {
				res[f.Name] = dumpValue(v.Field(i))
			}
		}
		return res
	case reflect.Func:
		return nil
	default:
		panic(fmt.Sprintf("BUG: unsupported kind %s", v.Kind()))
	}
}

func dumpPure(t *testing.T, base string, names []string, args ...any) {
	rec := map[string]any{"name": t.Name()}
	m := map[string]any{}
	for i, name := range names {
		m[name] = dumpValue(reflect.ValueOf(&args[i]).Elem())
	}
	rec["args"] = m
	dumpWrite(os.Getenv("DUMP_DIR")+"/pure_"+base+".jsonl", rec)
}

var dumpIncrementalSeen sync.Map

func dumpSeriesList(tss []*timeseries) []any {
	series := []any{}
	for _, ts := range tss {
		vs, bits := dumpFloats(ts.Values)
		series = append(series, map[string]any{"metric_name": ts.MetricName.String(), "timestamps": ts.Timestamps, "values": vs, "value_bits": bits})
	}
	return series
}

func dumpIncrementalAggr(base, name string, input []any, tss []*timeseries) {
	series := dumpSeriesList(tss)
	key := fmt.Sprint(series)
	if prev, loaded := dumpIncrementalSeen.LoadOrStore(name, key); loaded {
		if prev.(string) != key {
			panic(fmt.Sprintf("incremental aggregation %q gave different results on repeated runs", name))
		}
		return
	}
	dumpWrite(os.Getenv("DUMP_DIR")+"/pure_"+base+"_actual.jsonl", map[string]any{"name": "TestIncrementalAggr/" + name, "func": name, "input": input, "result": series})
}

var _ = math.NaN
