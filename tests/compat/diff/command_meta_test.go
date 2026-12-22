package diff

import (
	"bytes"
	"os"
	"reflect"
	"sort"
	"strings"
	"testing"

	"larderkv.local/compat/util"
)

// metaPair opens a connection to each server, both in the given protocol.
func metaPair(t *testing.T, ours, ref string, proto string) (*Conn, *Conn) {
	t.Helper()
	a, b := mustDial(t, ours), mustDial(t, ref)
	t.Cleanup(func() { a.Close(); b.Close() })
	for _, c := range []*Conn{a, b} {
		if _, err := c.Do("HELLO", proto); err != nil {
			t.Fatal(err)
		}
	}
	return a, b
}

func mustDo(t *testing.T, c *Conn, args ...string) Reply {
	t.Helper()
	r, err := c.Do(args...)
	if err != nil {
		t.Fatalf("%v: %v", args, err)
	}
	return r
}

// sortedByName keeps the entries of a list whose first element is in keep (all if keep is nil), sorted by
// name: Redis emits subcommands in dict order, LarderKV sorted.
func sortedByName(entries []Reply, keep map[string]bool) []Reply {
	var out []Reply
	for _, e := range entries {
		if keep == nil || keep[e.Elems[0].Str] {
			out = append(out, e)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Elems[0].Str < out[j].Elems[0].Str })
	return out
}

func infoByName(r Reply) map[string]Reply {
	m := map[string]Reply{}
	for _, e := range r.Elems {
		if !e.Null && len(e.Elems) > 0 {
			m[e.Elems[0].Str] = e
		}
	}
	return m
}

// docsByName splits a COMMAND DOCS reply (a flat name, doc, name, doc... list in both protocols).
func docsByName(r Reply) map[string]Reply {
	m := map[string]Reply{}
	for i := 0; i+1 < len(r.Elems); i += 2 {
		m[r.Elems[i].Str] = r.Elems[i+1]
	}
	return m
}

// normaliseDoc returns doc with its "subcommands" value filtered to keep and sorted by name.
func normaliseDoc(doc Reply, keep map[string]bool) Reply {
	out := doc
	out.Elems = append([]Reply(nil), doc.Elems...)
	for i := 0; i+1 < len(out.Elems); i += 2 {
		if out.Elems[i].Str != "subcommands" {
			continue
		}
		subs := out.Elems[i+1]
		var pairs [][2]Reply
		for j := 0; j+1 < len(subs.Elems); j += 2 {
			if keep == nil || keep[subs.Elems[j].Str] {
				pairs = append(pairs, [2]Reply{subs.Elems[j], normaliseDoc(subs.Elems[j+1], nil)})
			}
		}
		sort.Slice(pairs, func(x, y int) bool { return pairs[x][0].Str < pairs[y][0].Str })
		subs.Elems = nil
		for _, p := range pairs {
			subs.Elems = append(subs.Elems, p[0], p[1])
		}
		out.Elems[i+1] = subs
	}
	return out
}

func subNames(info Reply) map[string]bool {
	keep := map[string]bool{}
	if len(info.Elems) >= 10 {
		for _, s := range info.Elems[9].Elems {
			keep[s.Elems[0].Str] = true
		}
	}
	return keep
}

// compareInfo checks elements 7-9 (ACL categories, tips, key specs) byte for byte and element 10
// (subcommands) as a set filtered to LarderKV's. Elements 1-6 come from LarderKV's own registry.
func compareInfo(t *testing.T, name string, ours, ref Reply, top bool) {
	t.Helper()
	if len(ours.Elems) != 10 || len(ref.Elems) != 10 {
		t.Errorf("%s: COMMAND INFO has %d / %d elements, want 10", name, len(ours.Elems), len(ref.Elems))
		return
	}
	if !top {
		for i := 0; i < 6; i++ { // a subcommand's own arity/flags are compared too
			if !reflect.DeepEqual(ours.Elems[i], ref.Elems[i]) {
				t.Errorf("%s: element %d\nlarderkv: %s\nredis:   %s", name, i+1, ours.Elems[i], ref.Elems[i])
			}
		}
	}
	for i := 6; i < 9; i++ {
		if !reflect.DeepEqual(ours.Elems[i], ref.Elems[i]) {
			t.Errorf("%s: element %d\nlarderkv: %s\nredis:   %s", name, i+1, ours.Elems[i], ref.Elems[i])
		}
	}
	keep := subNames(ours)
	a := sortedByName(ours.Elems[9].Elems, keep)
	b := sortedByName(ref.Elems[9].Elems, keep)
	if len(a) != len(keep) || len(b) != len(keep) {
		t.Errorf("%s: subcommands larderkv %d, redis %d (filtered), want %d", name, len(a), len(b), len(keep))
		return
	}
	for i := range a {
		compareInfo(t, a[i].Elems[0].Str, a[i], b[i], false)
	}
}

func compareDocs(t *testing.T, name string, ours, ref Reply) {
	t.Helper()
	keep := map[string]bool{}
	for i := 0; i+1 < len(ours.Elems); i += 2 {
		if ours.Elems[i].Str == "subcommands" {
			for j := 0; j < len(ours.Elems[i+1].Elems); j += 2 {
				keep[ours.Elems[i+1].Elems[j].Str] = true
			}
		}
	}
	a, b := normaliseDoc(ours, keep), normaliseDoc(ref, keep)
	if !reflect.DeepEqual(a, b) {
		t.Errorf("%s: COMMAND DOCS differ\nlarderkv: %s\nredis:   %s", name, a, b)
	}
}

func TestCommandMetaMatchesRedis(t *testing.T) {
	ref := os.Getenv("LARDERKV_REF_ADDR")
	if ref == "" {
		if os.Getenv("LARDERKV_DIFF_REQUIRED") != "" {
			t.Fatal("LARDERKV_DIFF_REQUIRED is set but LARDERKV_REF_ADDR is empty: no Redis 7.2 reference to diff against")
		}
		t.Skip("set LARDERKV_REF_ADDR to a Redis 7.2 server (scripts/compat.sh --diff does this)")
	}
	srv := util.StartServer(t, nil)
	defer srv.Close()
	for _, proto := range []string{"2", "3"} {
		t.Run("resp"+proto, func(t *testing.T) {
			a, b := metaPair(t, srv.HostPort(), ref, proto)
			checkMetaTables(t, a, b)
		})
	}
	t.Run("raw", func(t *testing.T) { checkRawReplies(t, srv.HostPort(), ref) })
}

func checkMetaTables(t *testing.T, a, b *Conn) {
	listA, listB := mustDo(t, a, "COMMAND", "LIST"), mustDo(t, b, "COMMAND", "LIST")
	inRef := map[string]bool{}
	for _, e := range listB.Elems {
		inRef[e.Str] = true
	}
	var common []string
	for _, e := range listA.Elems {
		if inRef[e.Str] {
			common = append(common, e.Str)
		}
	}
	if len(common) < 100 {
		t.Fatalf("only %d commands in both COMMAND LISTs", len(common))
	}
	infoA, infoB := infoByName(mustDo(t, a, "COMMAND", "INFO")), infoByName(mustDo(t, b, "COMMAND", "INFO"))
	docsA, docsB := docsByName(mustDo(t, a, "COMMAND", "DOCS")), docsByName(mustDo(t, b, "COMMAND", "DOCS"))
	for _, name := range common {
		ia, ok1 := infoA[name]
		ib, ok2 := infoB[name]
		if !ok1 || !ok2 {
			t.Errorf("%s: missing from COMMAND INFO (larderkv %v, redis %v)", name, ok1, ok2)
			continue
		}
		compareInfo(t, name, ia, ib, true)
		da, ok1 := docsA[name]
		db, ok2 := docsB[name]
		if !ok1 || !ok2 {
			t.Errorf("%s: missing from COMMAND DOCS (larderkv %v, redis %v)", name, ok1, ok2)
			continue
		}
		compareDocs(t, name, da, db)
	}
	// container|subcommand names resolve as in Redis
	ia := mustDo(t, a, "COMMAND", "INFO", "config|get")
	ib := mustDo(t, b, "COMMAND", "INFO", "config|get")
	if len(ia.Elems) != 1 || len(ib.Elems) != 1 || ia.Elems[0].Null {
		t.Fatalf("COMMAND INFO config|get: larderkv %s, redis %s", ia, ib)
	}
	compareInfo(t, "config|get", ia.Elems[0], ib.Elems[0], false)
	da := docsByName(mustDo(t, a, "COMMAND", "DOCS", "config|get"))
	db := docsByName(mustDo(t, b, "COMMAND", "DOCS", "config|get"))
	if len(da) != 1 || len(db) != 1 {
		t.Fatalf("COMMAND DOCS config|get: larderkv %d entries, redis %d", len(da), len(db))
	}
	for name := range db {
		compareDocs(t, name, da[name], db[name])
	}
	t.Logf("compared %d commands in both lists", len(common))
}

func checkRawReplies(t *testing.T, ours, ref string) {
	a, b := mustDial(t, ours), mustDial(t, ref)
	defer a.Close()
	defer b.Close()
	for _, c := range []*Conn{a, b} {
		mustDo(t, c, "FLUSHALL")
		mustDo(t, c, "SET", "a", "1")
		mustDo(t, c, "SET", "int", "12345")
		mustDo(t, c, "SET", "emb", "hello")
		mustDo(t, c, "SET", "raw", strings.Repeat("x", 100))
	}
	raw := func(args ...string) ([]byte, []byte) {
		_, ra, err1 := a.DoRaw(args...)
		_, rb, err2 := b.DoRaw(args...)
		if err1 != nil || err2 != nil {
			t.Fatalf("%v: %v / %v", args, err1, err2)
		}
		return ra, rb
	}
	for _, cmd := range [][]string{
		{"TOUCH", "a", "b"},
		{"OBJECT", "ENCODING", "int"},
		{"OBJECT", "ENCODING", "emb"},
		{"OBJECT", "ENCODING", "raw"},
		{"CONFIG", "GET", "databases"},
	} {
		if ra, rb := raw(cmd...); !bytes.Equal(ra, rb) {
			t.Errorf("%v\nlarderkv: %q\nredis:   %q", cmd, ra, rb)
		}
	}
	helpA, helpB := mustDo(t, a, "OBJECT", "HELP"), mustDo(t, b, "OBJECT", "HELP")
	if !reflect.DeepEqual(dropIdletime(helpA), dropIdletime(helpB)) {
		t.Errorf("OBJECT HELP\nlarderkv: %s\nredis:   %s", helpA, helpB)
	}
	for _, cmd := range []string{"TIME", "LASTSAVE"} {
		ra, rb := mustDo(t, a, cmd), mustDo(t, b, cmd)
		if !sameShape(ra, rb) {
			t.Errorf("%s shape: larderkv %s, redis %s", cmd, ra, rb)
		}
	}
}

func dropIdletime(r Reply) Reply {
	out := r
	out.Elems = nil
	skipping := false
	for _, e := range r.Elems {
		if strings.HasPrefix(e.Str, "IDLETIME") {
			skipping = true // the title line and its indented description
			continue
		}
		if skipping && strings.HasPrefix(e.Str, " ") {
			continue
		}
		skipping = false
		out.Elems = append(out.Elems, e)
	}
	return out
}
