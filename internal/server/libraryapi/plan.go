package libraryapi

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"strconv"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// PlanSource computes the `plan` event (docs/API.md 2) for the current catalog. The storage
// package (B4, wired by C4) installs the real planner with SetPlanSource; until then
// ProvisionalPlan is used.
type PlanSource func(ctx context.Context, c *catalog.Catalog) (events.PlanData, error)

// SetPlanSource installs the planner used for `plan` events (nil restores ProvisionalPlan).
func (a *API) SetPlanSource(p PlanSource) {
	a.mu.Lock()
	a.planSource = p
	a.mu.Unlock()
}

// PlanChanged asks for a `plan` event: the plan is recomputed shortly (debounced) and published.
// Every write of this package that can change the diff of desired and actual state calls it;
// other packages may call it too. It never blocks.
func (a *API) PlanChanged() {
	select {
	case a.planKick <- struct{}{}:
	default:
	}
}

func (a *API) planLoop() {
	defer close(a.stopped)
	for {
		select {
		case <-a.stop:
			return
		case <-a.planKick:
		}
		select {
		case <-a.stop:
			return
		case <-time.After(a.debounce):
		}
		a.mu.Lock()
		src := a.planSource
		a.mu.Unlock()
		if src == nil {
			src = ProvisionalPlan
		}
		var data events.PlanData
		err := a.lib.Use(func(c *catalog.Catalog) error {
			ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
			defer cancel()
			var err error
			data, err = src(ctx, c)
			return err
		})
		if err != nil {
			var he *server.HTTPError
			if !errors.Is(err, server.ErrNoLibrary) && !errors.As(err, &he) {
				a.log.Printf("plan event: %v", err)
			}
			continue
		}
		a.pub.Publish(events.Plan(data))
	}
}

// ProvisionalPlan summarises the sync plan from the catalog alone, with the rows of
// STORAGE.md 7.3 (catalog.Asset.PlanKind): one operation per stored asset whose desired and
// actual state differ and that has no live operation. plan_id is a digest of the (asset,
// operation) list, so the same diff gives the same id. bytes is the size of the originals of
// promote, demote, move and trash (sidecar sizes are not known here). Demotions are held unless
// auto_demote is on. It is replaced by the planner of WP-B4 through SetPlanSource.
func ProvisionalPlan(ctx context.Context, c *catalog.Catalog) (events.PlanData, error) {
	var out events.PlanData
	settings, err := c.Settings(ctx)
	if err != nil {
		return out, err
	}
	auto := autoDemoteOf(settings[catalog.SettingConfig])
	h := sha256.New()
	err = c.View(ctx, func(conn *sqlite.Conn) error {
		// The pending bit of facet_key (>= 16384, see the schema) finds the assets that differ
		// on an index.
		rows := conn.Query(`SELECT a.id, a.size, a.tier, a.want_tier, a.stored_path, a.want_path, a.meta_rev,
			a.sidecar_rev_stored, ifnull(a.trashed_at, '') FROM assets a INDEXED BY assets_facets
			WHERE a.trashed IN (0, 1) AND a.stack_top IN (0, 1) AND a.facet_key >= 16384
			AND a.sync_pending = 1 AND a.tier <> '' AND a.live_ops = 0 ORDER BY a.id`)
		for rows.Next() {
			a := catalog.Asset{ID: rows.Int64(0), Size: rows.Int64(1), Tier: rows.Text(2), WantTier: rows.Text(3),
				StoredPath: rows.Text(4), WantPath: rows.Text(5), MetaRev: rows.Int64(6), SidecarRevStored: rows.Int64(7),
				TrashedAt: rows.Text(8)}
			kind := a.PlanKind()
			switch kind {
			case "promote":
				out.Counts.Promote++
			case "demote":
				out.Counts.Demote++
				if !auto {
					out.HeldDemotions++
				}
			case "move":
				out.Counts.Move++
			case "sidecar_put":
				out.Counts.SidecarPut++
			case "trash":
				out.Counts.Trash++
			default:
				continue
			}
			if kind != "sidecar_put" {
				out.Bytes += a.Size
			}
			h.Write([]byte(strconv.FormatInt(a.ID, 10) + " " + kind + " " + a.WantPath + " " + strconv.FormatInt(a.MetaRev, 10) + "\n"))
		}
		return rows.Err()
	})
	out.PlanID = "p_" + hex.EncodeToString(h.Sum(nil))[:16]
	return out, err
}

// autoDemoteOf reads auto_demote from the catalog copy of the settings object.
func autoDemoteOf(config string) bool {
	var cfg struct {
		AutoDemote bool `json:"auto_demote"`
	}
	_ = json.Unmarshal([]byte(config), &cfg)
	return cfg.AutoDemote
}
