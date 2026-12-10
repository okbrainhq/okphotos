package catalog_test

import (
	"context"
	"errors"
	"fmt"
	"math/rand/v2"
	"reflect"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
)

// applyPlan makes the actual storage state equal to the desired one, as an applied batch
// would (tier, stored_path, sidecar).
func applyPlan(t testing.TB, c *catalog.Catalog, id int64) {
	t.Helper()
	err := c.Update(context.Background(), func(tx *catalog.Tx) error {
		return tx.Conn().Exec("UPDATE assets SET tier = want_tier, stored_path = want_path, sidecar_rev_stored = meta_rev WHERE id = ?", id)
	})
	if err != nil {
		t.Fatal(err)
	}
}

func setRaw(t testing.TB, c *catalog.Catalog, id int64, rating int, flag string) {
	t.Helper()
	err := c.Update(context.Background(), func(tx *catalog.Tx) error {
		_, err := tx.RestoreMarks(id, catalog.Marks{Rating: rating, Flag: flag, Label: "none"})
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
	applyPlan(t, c, id)
}

// tierPlan is the tier part of the next plan: "promote", "demote" or "" (nothing; a sidecar
// write for the changed marks is not a tier change).
func tierPlan(a catalog.Asset) string {
	switch k := a.PlanKind(); k {
	case "promote", "demote":
		return k
	case "", "sidecar_put":
		return ""
	default:
		return "unexpected:" + k
	}
}

type step struct {
	key string // the key pressed, for messages
	ch  catalog.MarksChange
}

var (
	press = func(n int) step { return step{fmt.Sprint(n), catalog.MarksChange{Rating: ip(n)}} }
	keyP  = step{"P", catalog.MarksChange{Flag: sp("pick")}}
	keyU  = step{"U", catalog.MarksChange{Flag: sp("none")}}
	keyX  = step{"X", catalog.MarksChange{Flag: sp("reject")}}
	raise = step{"]", catalog.MarksChange{RatingDelta: 1}}
	lower = step{"[", catalog.MarksChange{RatingDelta: -1}}
	undo  = func(r int, f string) step {
		return step{"undo", catalog.MarksChange{Rating: ip(r), Flag: sp(f)}}
	}
)

// Every row of PLAN 6.13, of STORAGE.md 12.3 (two more rows) and of the API.md 4.5 table.
// "Next plan" assumes each row follows an apply of the row before it when chained.
func TestMarksTable613(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "2026/marks")
	type row struct {
		name  string
		chain bool // continues from the previous row's photo after an apply
		start struct {
			rating int
			flag   string
		}
		steps     []step
		stars     int
		flag      string
		wantTier  string
		next      string // "promote", "demote" or ""
		nextState string // pending state of the tier operation
	}
	rows := []row{
		{name: "Press 3", steps: []step{press(3)}, stars: 3, flag: "pick", wantTier: "picked", next: "promote", nextState: "planned"},
		{name: "Then press 0", chain: true, steps: []step{press(0)}, stars: 0, flag: "pick", wantTier: "picked", next: ""},
		{name: "Then press U", chain: true, steps: []step{keyU}, stars: 0, flag: "none", wantTier: "working", next: "demote", nextState: "held"},
		{name: "Press P with no stars", steps: []step{keyP}, stars: 0, flag: "pick", wantTier: "picked", next: "promote", nextState: "planned"},
		{name: "Press 4 on a rejected photo", start: struct {
			rating int
			flag   string
		}{0, "reject"}, steps: []step{press(4)}, stars: 4, flag: "pick", wantTier: "picked", next: "promote", nextState: "planned"},
		{name: "Press 3, then U, before any apply", steps: []step{press(3), keyU}, stars: 3, flag: "none", wantTier: "working", next: ""},
		// STORAGE.md 12.3 extra rows
		{name: "Press [ on an unpicked 4-star photo", start: struct {
			rating int
			flag   string
		}{4, "none"}, steps: []step{lower}, stars: 3, flag: "none", wantTier: "working", next: ""},
		{name: "Press ] on an unpicked 3-star photo", start: struct {
			rating int
			flag   string
		}{3, "none"}, steps: []step{raise}, stars: 4, flag: "pick", wantTier: "picked", next: "promote", nextState: "planned"},
		// API.md 4.5 extra rows
		{name: "Undo of the first row", start: struct {
			rating int
			flag   string
		}{0, "none"}, steps: []step{press(3), undo(0, "none")}, stars: 0, flag: "none", wantTier: "working", next: ""},
		{name: "Press 2 on an unpicked 4-star photo", start: struct {
			rating int
			flag   string
		}{4, "none"}, steps: []step{press(2)}, stars: 2, flag: "none", wantTier: "working", next: ""},
		// and the other direction of each key, for completeness
		{name: "Press X on a picked 3-star photo", start: struct {
			rating int
			flag   string
		}{3, "pick"}, steps: []step{keyX}, stars: 3, flag: "reject", wantTier: "working", next: "demote", nextState: "held"},
		{name: "Press [ on a picked 1-star photo", start: struct {
			rating int
			flag   string
		}{1, "pick"}, steps: []step{lower}, stars: 0, flag: "pick", wantTier: "picked", next: ""},
		{name: "Press ] on a 5-star rejected photo", start: struct {
			rating int
			flag   string
		}{5, "reject"}, steps: []step{raise}, stars: 5, flag: "pick", wantTier: "picked", next: "promote", nextState: "planned"},
		{name: "Press [ on an unrated photo", start: struct {
			rating int
			flag   string
		}{0, "reject"}, steps: []step{lower}, stars: 0, flag: "reject", wantTier: "working", next: ""},
	}
	var id int64
	for i, r := range rows {
		if !r.chain {
			id = insertAsset(t, c, f.ID, fmt.Sprintf("row%02d.jpg", i))
			if r.start.flag != "" {
				setRaw(t, c, id, r.start.rating, r.start.flag)
			}
		} else {
			applyPlan(t, c, id)
		}
		for _, s := range r.steps {
			if _, err := c.SetMarks(ctx, []int64{id}, s.ch, true); err != nil {
				t.Fatalf("%s: key %s: %v", r.name, s.key, err)
			}
		}
		a := asset(t, c, id)
		if a.Rating != r.stars || a.Flag != r.flag || a.WantTier != r.wantTier {
			t.Errorf("%s: got %d stars, %s, want_tier %s; want %d, %s, %s", r.name, a.Rating, a.Flag, a.WantTier, r.stars, r.flag, r.wantTier)
		}
		if got := tierPlan(a); got != r.next {
			t.Errorf("%s: next plan %q, want %q", r.name, got, r.next)
		}
		if r.next != "" && (a.Pending == nil || a.Pending.Kind != r.next || a.Pending.State != r.nextState) {
			t.Errorf("%s: pending %+v, want %s/%s", r.name, a.Pending, r.next, r.nextState)
		}
	}
}

// Every row of the STORAGE.md 12.2 table, the meta_rev rule and the result fields.
func TestSetMarksRules(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "2026/rules")
	n := 0
	fresh := func(rating int, flag string, damaged bool) int64 {
		n++
		id := insertAsset(t, c, f.ID, fmt.Sprintf("a%03d.jpg", n), func(a *catalog.NewAsset) { a.Damaged = damaged })
		setRaw(t, c, id, rating, flag)
		return id
	}
	type tc struct {
		name       string
		rating     int
		flag       string
		damaged    bool
		ch         catalog.MarksChange
		wantRating int
		wantFlag   string
		wantLabel  string
		wantTier   string
		changed    bool
	}
	cases := []tc{
		// rating >= 1 and not below the old rating, no flag: pick (R1)
		{"set 3 on unrated none", 0, "none", false, catalog.MarksChange{Rating: ip(3)}, 3, "pick", "none", "picked", true},
		{"set 3 on rejected", 1, "reject", false, catalog.MarksChange{Rating: ip(3)}, 3, "pick", "none", "picked", true},
		{"set equal rating on unpicked", 3, "none", false, catalog.MarksChange{Rating: ip(3)}, 3, "pick", "none", "picked", true},
		{"set equal rating on picked: no change", 3, "pick", false, catalog.MarksChange{Rating: ip(3)}, 3, "pick", "none", "picked", false},
		{"raise ] on 2-star none", 2, "none", false, catalog.MarksChange{RatingDelta: 1}, 3, "pick", "none", "picked", true},
		{"raise ] on 5 star clamps and picks", 5, "none", false, catalog.MarksChange{RatingDelta: 1}, 5, "pick", "none", "picked", true},
		// rating >= 1 but below the old rating, no flag: unchanged (R2)
		{"lower 4→2 on none", 4, "none", false, catalog.MarksChange{Rating: ip(2)}, 2, "none", "none", "working", true},
		{"lower 4→2 on reject", 4, "reject", false, catalog.MarksChange{Rating: ip(2)}, 2, "reject", "none", "working", true},
		{"lower 4→2 on pick", 4, "pick", false, catalog.MarksChange{Rating: ip(2)}, 2, "pick", "none", "picked", true},
		{"lower [ 2→1 on none", 2, "none", false, catalog.MarksChange{RatingDelta: -1}, 1, "none", "none", "working", true},
		// rating = 0, no flag: unchanged (R2)
		{"clear 0 on pick", 3, "pick", false, catalog.MarksChange{Rating: ip(0)}, 0, "pick", "none", "picked", true},
		{"clear 0 on none", 3, "none", false, catalog.MarksChange{Rating: ip(0)}, 0, "none", "none", "working", true},
		{"clear 0 on unrated reject: nothing", 0, "reject", false, catalog.MarksChange{Rating: ip(0)}, 0, "reject", "none", "working", false},
		{"lower [ on 0: nothing", 0, "none", false, catalog.MarksChange{RatingDelta: -1}, 0, "none", "none", "working", false},
		// flag only (R3): set, stars kept
		{"U on 3-star pick", 3, "pick", false, catalog.MarksChange{Flag: sp("none")}, 3, "none", "none", "working", true},
		{"X on 3-star pick", 3, "pick", false, catalog.MarksChange{Flag: sp("reject")}, 3, "reject", "none", "working", true},
		{"P on 0-star reject", 0, "reject", false, catalog.MarksChange{Flag: sp("pick")}, 0, "pick", "none", "picked", true},
		// rating and flag: set as given, R1 does not apply (undo)
		{"undo to 3 stars none", 0, "pick", false, catalog.MarksChange{Rating: ip(3), Flag: sp("none")}, 3, "none", "none", "working", true},
		{"rating 5 with reject", 2, "none", false, catalog.MarksChange{Rating: ip(5), Flag: sp("reject")}, 5, "reject", "none", "working", true},
		// label only: marks and tier untouched
		{"label red on pick", 2, "pick", false, catalog.MarksChange{Label: sp("red")}, 2, "pick", "red", "picked", true},
		{"label red on none", 2, "none", false, catalog.MarksChange{Label: sp("red")}, 2, "none", "red", "working", true},
		{"label with rating", 0, "none", false, catalog.MarksChange{Rating: ip(1), Label: sp("blue")}, 1, "pick", "blue", "picked", true},
		// any, on a damaged asset: flag stored as computed, want_tier stays working (R4)
		{"damaged: set 4", 0, "none", true, catalog.MarksChange{Rating: ip(4)}, 4, "pick", "none", "working", true},
		{"damaged: P", 0, "none", true, catalog.MarksChange{Flag: sp("pick")}, 0, "pick", "none", "working", true},
		{"damaged: lower", 4, "pick", true, catalog.MarksChange{RatingDelta: -1}, 3, "pick", "none", "working", true},
	}
	for _, x := range cases {
		id := fresh(x.rating, x.flag, x.damaged)
		before := asset(t, c, id)
		res, err := c.SetMarks(ctx, []int64{id}, x.ch, false)
		if err != nil {
			t.Fatalf("%s: %v", x.name, err)
		}
		if len(res) != 1 {
			t.Fatalf("%s: %d results", x.name, len(res))
		}
		r := res[0]
		a := asset(t, c, id)
		want := catalog.Marks{Rating: x.wantRating, Flag: x.wantFlag, Label: x.wantLabel}
		if r.Marks != want || (catalog.Marks{Rating: a.Rating, Flag: a.Flag, Label: a.Label}) != want {
			t.Errorf("%s: result %+v, stored %d/%s/%s, want %+v", x.name, r.Marks, a.Rating, a.Flag, a.Label, want)
		}
		if r.WantTier != x.wantTier || a.WantTier != x.wantTier {
			t.Errorf("%s: want_tier %s (stored %s), want %s", x.name, r.WantTier, a.WantTier, x.wantTier)
		}
		if r.Prev != (catalog.Marks{Rating: before.Rating, Flag: before.Flag, Label: before.Label}) {
			t.Errorf("%s: prev %+v", x.name, r.Prev)
		}
		if r.Changed != x.changed {
			t.Errorf("%s: changed %v, want %v", x.name, r.Changed, x.changed)
		}
		wantRev := before.MetaRev
		if x.changed {
			wantRev++
		}
		if a.MetaRev != wantRev || r.MetaRev != wantRev {
			t.Errorf("%s: meta_rev %d (result %d), want %d", x.name, a.MetaRev, r.MetaRev, wantRev)
		}
		if r.Damaged != x.damaged || r.Tier != before.Tier {
			t.Errorf("%s: damaged %v tier %q", x.name, r.Damaged, r.Tier)
		}
	}
}

func TestSetMarksValidationIsAllOrNothing(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "2026/v")
	a := insertAsset(t, c, f.ID, "a.jpg")
	b := insertAsset(t, c, f.ID, "b.jpg")
	bad := []struct {
		ids   []int64
		ch    catalog.MarksChange
		param string
	}{
		{[]int64{a}, catalog.MarksChange{}, "ids"},
		{[]int64{a}, catalog.MarksChange{Rating: ip(6)}, "rating"},
		{[]int64{a}, catalog.MarksChange{Rating: ip(-1)}, "rating"},
		{[]int64{a}, catalog.MarksChange{RatingDelta: 2}, "rating_delta"},
		{[]int64{a}, catalog.MarksChange{Rating: ip(1), RatingDelta: 1}, "rating_delta"},
		{[]int64{a}, catalog.MarksChange{Flag: sp("picked")}, "flag"},
		{[]int64{a}, catalog.MarksChange{Label: sp("orange")}, "label"},
		{[]int64{a, b, a}, catalog.MarksChange{Rating: ip(3)}, "ids"},
		{nil, catalog.MarksChange{Rating: ip(3)}, "ids"},
	}
	for _, x := range bad {
		_, err := c.SetMarks(ctx, x.ids, x.ch, true)
		var pe *catalog.ParamError
		if !errors.As(err, &pe) || pe.Param != x.param || !errors.Is(err, catalog.ErrInvalid) {
			t.Errorf("%+v: err %v, want ParamError %q", x, err, x.param)
		}
	}
	_, err := c.SetMarks(ctx, []int64{a, 999, b, 998}, catalog.MarksChange{Rating: ip(3)}, true)
	var nf *catalog.NotFoundError
	if !errors.As(err, &nf) || nf.What != "asset" || !reflect.DeepEqual(nf.IDs, []int64{998, 999}) || !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown ids: %v", err)
	}
	_, err = c.SetMarksItems(ctx, []catalog.MarksItem{{ID: a, Rating: ip(2)}, {ID: b, Flag: sp("bogus")}})
	if !errors.Is(err, catalog.ErrInvalid) {
		t.Fatalf("bad item: %v", err)
	}
	_, err = c.SetMarksItems(ctx, []catalog.MarksItem{{ID: a, Rating: ip(2)}, {ID: b}})
	if !errors.Is(err, catalog.ErrInvalid) {
		t.Fatalf("empty item: %v", err)
	}
	_, err = c.SetMarksItems(ctx, []catalog.MarksItem{{ID: a, Rating: ip(2)}, {ID: 12345, Rating: ip(1)}})
	if !errors.Is(err, catalog.ErrNotFound) {
		t.Fatalf("unknown item id: %v", err)
	}
	for _, id := range []int64{a, b} {
		x := asset(t, c, id)
		if x.Rating != 0 || x.Flag != "none" || x.MetaRev != 0 {
			t.Errorf("asset %d changed by a failed call: %d %s rev %d", id, x.Rating, x.Flag, x.MetaRev)
		}
	}
}

// with_stack applies the change to the other members once, in request order; the items form
// applies per-asset changes (undo) and never adds members.
func TestSetMarksStacksAndItems(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "2026/stack")
	raw := insertAsset(t, c, f.ID, "P1.ARW", func(n *catalog.NewAsset) { n.Kind = "raw" })
	jpg := insertAsset(t, c, f.ID, "P1.JPG")
	other := insertAsset(t, c, f.ID, "P2.JPG")
	if err := c.Update(ctx, func(tx *catalog.Tx) error { return tx.SetStack(raw, jpg) }); err != nil {
		t.Fatal(err)
	}
	res, err := c.SetMarks(ctx, []int64{other, raw}, catalog.MarksChange{Rating: ip(2)}, true)
	if err != nil {
		t.Fatal(err)
	}
	var order []int64
	for _, r := range res {
		order = append(order, r.ID)
	}
	if !reflect.DeepEqual(order, []int64{other, raw, jpg}) {
		t.Fatalf("order %v", order)
	}
	// a member reached twice is changed once
	res, err = c.SetMarks(ctx, []int64{jpg, raw}, catalog.MarksChange{RatingDelta: 1}, true)
	if err != nil {
		t.Fatal(err)
	}
	if len(res) != 2 || asset(t, c, raw).Rating != 3 || asset(t, c, jpg).Rating != 3 {
		t.Fatalf("double-reached member: %+v", res)
	}
	// without with_stack only the named asset changes
	if _, err := c.SetMarks(ctx, []int64{raw}, catalog.MarksChange{Flag: sp("reject")}, false); err != nil {
		t.Fatal(err)
	}
	if asset(t, c, jpg).Flag != "pick" || asset(t, c, raw).Flag != "reject" {
		t.Fatal("with_stack=false touched the stack")
	}
	// undo with items restores rating and flag together, R1 not applied
	res, err = c.SetMarksItems(ctx, []catalog.MarksItem{
		{ID: raw, Rating: ip(3), Flag: sp("none")},
		{ID: jpg, Rating: ip(0), Flag: sp("none"), Label: sp("green")},
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(res) != 2 {
		t.Fatalf("items added members: %+v", res)
	}
	if a := asset(t, c, raw); a.Rating != 3 || a.Flag != "none" || a.WantTier != "working" {
		t.Fatalf("undo raw: %+v", a)
	}
	if a := asset(t, c, jpg); a.Rating != 0 || a.Flag != "none" || a.Label != "green" {
		t.Fatalf("undo jpg: %+v", a)
	}
	d, err := c.AssetDetail(ctx, raw)
	if err != nil || !reflect.DeepEqual(d.StackMembers, []int64{raw, jpg}) || d.StackCount != 2 || !d.StackTop {
		t.Fatalf("stack detail %+v %v", d, err)
	}
}

// The raw path of sidecar restore and rebuild (R5): stored values as they are, no R1, R4 kept.
func TestRestoreMarksDoesNotRunR1(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "2026/restore")
	id := insertAsset(t, c, f.ID, "a.jpg")
	dmg := insertAsset(t, c, f.ID, "b.jpg", func(n *catalog.NewAsset) { n.Damaged = true })
	err := c.Update(ctx, func(tx *catalog.Tx) error {
		if ch, err := tx.RestoreMarks(id, catalog.Marks{Rating: 3, Flag: "none", Label: "red"}); err != nil || !ch {
			return fmt.Errorf("restore: %v %v", ch, err)
		}
		if ch, err := tx.RestoreMarks(id, catalog.Marks{Rating: 3, Flag: "none", Label: "red"}); err != nil || ch {
			return fmt.Errorf("unchanged restore: %v %v", ch, err)
		}
		_, err := tx.RestoreMarks(dmg, catalog.Marks{Rating: 5, Flag: "pick", Label: "none"})
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
	if a := asset(t, c, id); a.Rating != 3 || a.Flag != "none" || a.WantTier != "working" || a.MetaRev != 1 {
		t.Fatalf("starred photo unpicked on purpose must stay unpicked: %+v", a)
	}
	if a := asset(t, c, dmg); a.Flag != "pick" || a.WantTier != "working" {
		t.Fatalf("damaged pick: %+v", a)
	}
	// Insert with stored marks (rebuild) is the same raw path.
	nid, err := c.InsertAsset(ctx, catalog.NewAsset{SHA256: uniqueSHA(), Size: 1, Kind: "raw", FolderID: f.ID, Name: "c.dng",
		Tier: "picked", StoredPath: "2026/restore/c.dng", Rating: 4, Flag: "none", MetaRev: 7, SidecarRevStored: 7})
	if err != nil {
		t.Fatal(err)
	}
	if a := asset(t, c, nid); a.Rating != 4 || a.Flag != "none" || a.WantTier != "working" || a.PlanKind() != "demote" {
		t.Fatalf("rebuilt asset: %+v plan %s", a, a.PlanKind())
	}
	// SetDamaged re-derives want_tier
	pid := insertAsset(t, c, f.ID, "d.jpg")
	if _, err := c.SetMarks(ctx, []int64{pid}, catalog.MarksChange{Flag: sp("pick")}, false); err != nil {
		t.Fatal(err)
	}
	if err := c.Update(ctx, func(tx *catalog.Tx) error { return tx.SetDamaged(pid, true) }); err != nil {
		t.Fatal(err)
	}
	if a := asset(t, c, pid); a.WantTier != "working" || a.Flag != "pick" {
		t.Fatalf("SetDamaged: %+v", a)
	}
	// R4 is also a table constraint: a direct write cannot break it.
	err = c.Update(ctx, func(tx *catalog.Tx) error {
		return tx.Conn().Exec("UPDATE assets SET flag = 'pick' WHERE id = ?", id)
	})
	if !sqlite.IsConstraint(err, sqlite.CodeConstraintCheck) {
		t.Fatalf("flag change without want_tier: %v", err)
	}
}

// Property test of I7 over random sequences of marks writes: after every write, want_tier is
// picked exactly when flag is pick and the file is not damaged; no write that lowers or clears
// a rating (without an explicit flag) changes the flag; and the other rules hold per asset.
func TestI7Property(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "2026/i7")
	var ids []int64
	damaged := map[int64]bool{}
	for i := 0; i < 24; i++ {
		d := i%5 == 4
		id := insertAsset(t, c, f.ID, fmt.Sprintf("p%02d.jpg", i), func(n *catalog.NewAsset) { n.Damaged = d })
		ids = append(ids, id)
		damaged[id] = d
	}
	// a few stacks
	for i := 0; i+1 < 12; i += 3 {
		if err := c.Update(ctx, func(tx *catalog.Tx) error { return tx.SetStack(ids[i], ids[i+1]) }); err != nil {
			t.Fatal(err)
		}
	}
	rng := rand.New(rand.NewPCG(7, 7))
	flags := []string{"pick", "none", "reject"}
	labels := catalog.Labels
	randChange := func() catalog.MarksChange {
		var ch catalog.MarksChange
		for ch.Rating == nil && ch.RatingDelta == 0 && ch.Flag == nil && ch.Label == nil {
			switch rng.IntN(4) {
			case 0:
				ch.Rating = ip(rng.IntN(6))
			case 1:
				ch.RatingDelta = []int{-1, 1}[rng.IntN(2)]
			}
			if rng.IntN(3) == 0 {
				ch.Flag = sp(flags[rng.IntN(3)])
			}
			if rng.IntN(4) == 0 {
				ch.Label = sp(labels[rng.IntN(len(labels))])
			}
		}
		return ch
	}
	snapshot := func() map[int64]catalog.Asset {
		all, err := c.AssetsByIDs(ctx, ids)
		if err != nil {
			t.Fatal(err)
		}
		m := map[int64]catalog.Asset{}
		for _, a := range all {
			m[a.ID] = a
		}
		return m
	}
	writes := 3000
	if testing.Short() {
		writes = 500
	}
	before := snapshot()
	for w := 0; w < writes; w++ {
		var changes map[int64]catalog.MarksChange // what each asset received
		var err error
		switch op := rng.IntN(10); {
		case op < 6: // uniform form, maybe with stacks
			n := 1 + rng.IntN(4)
			perm := rng.Perm(len(ids))[:n]
			var sel []int64
			for _, i := range perm {
				sel = append(sel, ids[i])
			}
			ch := randChange()
			var res []catalog.MarkResult
			res, err = c.SetMarks(ctx, sel, ch, rng.IntN(2) == 0)
			changes = map[int64]catalog.MarksChange{}
			for _, r := range res {
				changes[r.ID] = ch
			}
		case op < 8: // items form
			n := 1 + rng.IntN(3)
			perm := rng.Perm(len(ids))[:n]
			var items []catalog.MarksItem
			changes = map[int64]catalog.MarksChange{}
			for _, i := range perm {
				ch := randChange()
				if ch.RatingDelta != 0 {
					ch.RatingDelta = 0
					ch.Rating = ip(rng.IntN(6))
				}
				items = append(items, catalog.MarksItem{ID: ids[i], Rating: ch.Rating, Flag: ch.Flag, Label: ch.Label})
				changes[ids[i]] = ch
			}
			_, err = c.SetMarksItems(ctx, items)
		case op < 9: // raw restore path
			id := ids[rng.IntN(len(ids))]
			m := catalog.Marks{Rating: rng.IntN(6), Flag: flags[rng.IntN(3)], Label: labels[rng.IntN(len(labels))]}
			err = c.Update(ctx, func(tx *catalog.Tx) error { _, err := tx.RestoreMarks(id, m); return err })
		default: // an invalid write changes nothing
			_, err = c.SetMarks(ctx, []int64{ids[0], 424242}, catalog.MarksChange{Rating: ip(5)}, false)
			if err == nil {
				t.Fatal("unknown id accepted")
			}
			err = nil
		}
		if err != nil {
			t.Fatalf("write %d: %v", w, err)
		}
		after := snapshot()
		for _, id := range ids {
			a, b := before[id], after[id]
			// I7, first half (R4)
			if (b.WantTier == "picked") != (b.Flag == "pick" && !damaged[id]) {
				t.Fatalf("write %d: asset %d flag %s damaged %v want_tier %s", w, id, b.Flag, damaged[id], b.WantTier)
			}
			ch, touched := changes[id]
			if !touched {
				continue
			}
			ratingGiven := ch.Rating != nil || ch.RatingDelta != 0
			// I7, second half (R2): a write that lowers or clears the rating keeps the flag
			if ch.Flag == nil && ratingGiven && (b.Rating < a.Rating || b.Rating == 0) && b.Flag != a.Flag {
				t.Fatalf("write %d: lowering %d→%d changed flag %s→%s", w, a.Rating, b.Rating, a.Flag, b.Flag)
			}
			// R1: setting or raising stars without a flag picks
			if ch.Flag == nil && ratingGiven && b.Rating >= 1 && b.Rating >= a.Rating && b.Flag != "pick" {
				t.Fatalf("write %d: rating %d→%d did not pick (flag %s)", w, a.Rating, b.Rating, b.Flag)
			}
			// R3: a flag write keeps the stars unless a rating is given too
			if !ratingGiven && b.Rating != a.Rating {
				t.Fatalf("write %d: flag/label write changed stars %d→%d", w, a.Rating, b.Rating)
			}
			if ch.Flag != nil && b.Flag != *ch.Flag {
				t.Fatalf("write %d: explicit flag %s stored as %s", w, *ch.Flag, b.Flag)
			}
			// a label never affects the flag
			if ch.Flag == nil && !ratingGiven && b.Flag != a.Flag {
				t.Fatalf("write %d: label write changed the flag", w)
			}
			// meta_rev bumps exactly when a mark changed
			changed := a.Rating != b.Rating || a.Flag != b.Flag || a.Label != b.Label
			if (changed && b.MetaRev != a.MetaRev+1) || (!changed && b.MetaRev != a.MetaRev) {
				t.Fatalf("write %d: meta_rev %d→%d, changed %v", w, a.MetaRev, b.MetaRev, changed)
			}
		}
		before = after
	}
}

func TestApplyMarksPure(t *testing.T) {
	// ApplyMarks is the single implementation; check its formula exhaustively against the
	// table of STORAGE.md 12.2.
	for r0 := 0; r0 <= 5; r0++ {
		for _, f0 := range catalog.Flags {
			old := catalog.Marks{Rating: r0, Flag: f0, Label: "none"}
			for r := 0; r <= 5; r++ {
				got := catalog.ApplyMarks(old, catalog.MarksChange{Rating: ip(r)})
				want := f0
				if r >= 1 && r >= r0 {
					want = "pick"
				}
				if got.Rating != r || got.Flag != want {
					t.Errorf("%+v rating %d → %+v", old, r, got)
				}
				for _, f := range catalog.Flags {
					got := catalog.ApplyMarks(old, catalog.MarksChange{Rating: ip(r), Flag: sp(f)})
					if got.Rating != r || got.Flag != f {
						t.Errorf("%+v rating %d flag %s → %+v", old, r, f, got)
					}
				}
			}
		}
	}
}
