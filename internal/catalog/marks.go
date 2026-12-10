package catalog

import (
	"context"

	"okphotos/internal/sqlite"
)

// Marks are the three marks of a photo (STORAGE.md 12).
type Marks struct {
	Rating int
	Flag   string // pick | none | reject
	Label  string // none | red | yellow | green | blue | purple
}

// MarksChange is one marks write. A nil field is not touched. RatingDelta (+1 or -1, the keys
// ']' and '[') is resolved per asset to an absolute rating clamped to 0..5; it cannot be given
// together with Rating.
type MarksChange struct {
	Rating      *int
	RatingDelta int
	Flag        *string
	Label       *string
}

// MarksItem is one entry of the per-asset form (API.md 4.5 items): RatingDelta is not allowed.
type MarksItem struct {
	ID     int64
	Rating *int
	Flag   *string
	Label  *string
}

// MarkResult is the state of one asset after SetMarks.
type MarkResult struct {
	ID       int64
	Marks           // the marks after the write
	Prev     Marks  // the marks before the write
	Changed  bool   // Marks differ from Prev (meta_rev was bumped)
	Damaged  bool   // damaged files never get want_tier = picked
	MetaRev  int64  // after the write
	Tier     string // actual tier ("" = inbox)
	WantTier string // after the write
	Pending  *Pending
}

func (ch MarksChange) validate(param string) error {
	if ch.Rating == nil && ch.RatingDelta == 0 && ch.Flag == nil && ch.Label == nil {
		return paramErr(param, "at least one of rating, rating_delta, flag, label is required")
	}
	if ch.Rating != nil && (*ch.Rating < 0 || *ch.Rating > 5) {
		return paramErr("rating", "must be an integer 0 to 5")
	}
	if ch.RatingDelta != 0 && ch.RatingDelta != 1 && ch.RatingDelta != -1 {
		return paramErr("rating_delta", "must be 1 or -1")
	}
	if ch.RatingDelta != 0 && ch.Rating != nil {
		return paramErr("rating_delta", "cannot be combined with rating")
	}
	if ch.Flag != nil && !inList(*ch.Flag, Flags) {
		return paramErr("flag", "must be pick, none or reject")
	}
	if ch.Label != nil && !inList(*ch.Label, Labels) {
		return paramErr("label", "must be none, red, yellow, green, blue or purple")
	}
	return nil
}

// ApplyMarks is the pure function of STORAGE.md 12.2: the marks after change is applied to
// old. It is the only implementation of R1-R3; SetMarks calls it for every asset.
//
//	rating' = given rating (or old+delta clamped to 0..5), else old.rating
//	flag'   = given flag
//	          pick       if no flag is given, a rating is given, rating' >= 1 and
//	                     rating' >= old.rating                                       (R1)
//	          old.flag   otherwise: lowering or clearing never changes the flag      (R2, I7)
//	label'  = given label, else old.label
func ApplyMarks(old Marks, ch MarksChange) Marks {
	m := old
	ratingGiven := false
	if ch.Rating != nil {
		m.Rating = *ch.Rating
		ratingGiven = true
	} else if ch.RatingDelta != 0 {
		m.Rating = old.Rating + ch.RatingDelta
		if m.Rating < 0 {
			m.Rating = 0
		}
		if m.Rating > 5 {
			m.Rating = 5
		}
		ratingGiven = true
	}
	switch {
	case ch.Flag != nil:
		m.Flag = *ch.Flag // R3 (and undo: rating and flag together store exactly those)
	case ratingGiven && m.Rating >= 1 && m.Rating >= old.Rating:
		m.Flag = "pick" // R1
	}
	if ch.Label != nil {
		m.Label = *ch.Label
	}
	return m
}

// SetMarks applies one change to every id (and, with withStack, to the other members of each
// asset's stack, once each) in one transaction: R1-R3 through ApplyMarks, want_tier by R4
// (never picked for a damaged file), meta_rev bumped on every asset whose marks changed. All or
// nothing: an invalid value, a duplicate id or an unknown id fails the whole call. Results are
// in request order, stack members directly after the asset that brought them in.
//
// This is the one place that enforces R1-R5 (R5); every user marks write goes through it.
func (c *Catalog) SetMarks(ctx context.Context, ids []int64, ch MarksChange, withStack bool) ([]MarkResult, error) {
	var out []MarkResult
	err := c.Update(ctx, func(tx *Tx) error {
		var err error
		out, err = tx.SetMarks(ids, ch, withStack)
		return err
	})
	return out, err
}

// SetMarksItems is the per-asset form (undo): each item is its own change, all in one
// transaction. Stack members are not added.
func (c *Catalog) SetMarksItems(ctx context.Context, items []MarksItem) ([]MarkResult, error) {
	var out []MarkResult
	err := c.Update(ctx, func(tx *Tx) error {
		var err error
		out, err = tx.SetMarksItems(items)
		return err
	})
	return out, err
}

// SetMarks is Catalog.SetMarks inside an open transaction.
func (tx *Tx) SetMarks(ids []int64, ch MarksChange, withStack bool) ([]MarkResult, error) {
	if err := ch.validate("ids"); err != nil {
		return nil, err
	}
	if err := checkIDs(tx.conn, "ids", ids); err != nil {
		return nil, err
	}
	all := ids
	if withStack {
		var err error
		if all, err = expandStacks(tx.conn, ids); err != nil {
			return nil, err
		}
	}
	changes := make([]MarksChange, len(all))
	for i := range changes {
		changes[i] = ch
	}
	return tx.applyMarks(all, changes)
}

// SetMarksItems is Catalog.SetMarksItems inside an open transaction.
func (tx *Tx) SetMarksItems(items []MarksItem) ([]MarkResult, error) {
	if len(items) == 0 {
		return nil, paramErr("items", "must list at least one item")
	}
	ids := make([]int64, len(items))
	changes := make([]MarksChange, len(items))
	for i, it := range items {
		ids[i] = it.ID
		changes[i] = MarksChange{Rating: it.Rating, Flag: it.Flag, Label: it.Label}
		if err := changes[i].validate("items"); err != nil {
			return nil, err
		}
	}
	if err := checkIDs(tx.conn, "items", ids); err != nil {
		return nil, err
	}
	return tx.applyMarks(ids, changes)
}

func (tx *Tx) applyMarks(ids []int64, changes []MarksChange) ([]MarkResult, error) {
	out := make([]MarkResult, 0, len(ids))
	for i, id := range ids {
		var r MarkResult
		r.ID = id
		var damaged int64
		err := tx.conn.QueryRow("SELECT rating, flag, label, damaged, meta_rev FROM assets WHERE id = ?", id).
			Scan(&r.Prev.Rating, &r.Prev.Flag, &r.Prev.Label, &damaged, &r.MetaRev)
		if err == sqlite.ErrNoRows {
			return nil, &NotFoundError{What: "asset", IDs: []int64{id}}
		}
		if err != nil {
			return nil, err
		}
		r.Damaged = damaged != 0
		r.Marks = ApplyMarks(r.Prev, changes[i])
		r.Changed = r.Marks != r.Prev
		r.WantTier = wantTier(r.Flag, r.Damaged)
		if r.Changed {
			r.MetaRev++
			if err := tx.conn.Exec("UPDATE assets SET rating = ?, flag = ?, label = ?, want_tier = ?, meta_rev = ? WHERE id = ?",
				r.Rating, r.Flag, r.Label, r.WantTier, r.MetaRev, id); err != nil {
				return nil, err
			}
		}
		out = append(out, r)
	}
	ad := autoDemote(tx.conn)
	for i := range out {
		a, err := getAssetAD(tx.conn, out[i].ID, ad)
		if err != nil {
			return nil, err
		}
		out[i].Tier = a.Tier
		out[i].WantTier = a.WantTier
		out[i].MetaRev = a.MetaRev
		out[i].Pending = a.Pending
	}
	return out, nil
}

// RestoreMarks is the raw write path of sidecar restore and catalog rebuild (R5): it stores the
// rating, flag and label exactly as given, without R1, derives want_tier from the flag (R4, a
// damaged file stays working) and bumps meta_rev when the marks changed. It reports whether they
// did.
func (tx *Tx) RestoreMarks(id int64, m Marks) (bool, error) {
	if m.Rating < 0 || m.Rating > 5 {
		return false, paramErr("rating", "must be an integer 0 to 5")
	}
	if !inList(m.Flag, Flags) {
		return false, paramErr("flag", "must be pick, none or reject")
	}
	if !inList(m.Label, Labels) {
		return false, paramErr("label", "must be none, red, yellow, green, blue or purple")
	}
	var old Marks
	var damaged int64
	err := tx.conn.QueryRow("SELECT rating, flag, label, damaged FROM assets WHERE id = ?", id).
		Scan(&old.Rating, &old.Flag, &old.Label, &damaged)
	if err == sqlite.ErrNoRows {
		return false, &NotFoundError{What: "asset", IDs: []int64{id}}
	}
	if err != nil {
		return false, err
	}
	if old == m {
		return false, nil
	}
	err = tx.conn.Exec("UPDATE assets SET rating = ?, flag = ?, label = ?, want_tier = ?, meta_rev = meta_rev + 1 WHERE id = ?",
		m.Rating, m.Flag, m.Label, wantTier(m.Flag, damaged != 0), id)
	return err == nil, err
}

// SetDamaged records the damaged mark (import, verify) and re-derives want_tier (R4) so a
// damaged file is never wanted in the picked tier.
func (tx *Tx) SetDamaged(id int64, damaged bool) error {
	n, err := tx.conn.ExecChanges(`UPDATE assets SET damaged = ?1,
		want_tier = CASE WHEN flag = 'pick' AND ?1 = 0 THEN 'picked' ELSE 'working' END WHERE id = ?2`, damaged, id)
	if err == nil && n == 0 {
		err = &NotFoundError{What: "asset", IDs: []int64{id}}
	}
	return err
}
