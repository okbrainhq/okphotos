package catalog

import (
	"context"

	"okphotos/internal/sqlite"
)

// ExplainQueries returns EXPLAIN QUERY PLAN of the first-page, count, facet and date-facet
// queries of f (tests and the perf report).
func (c *Catalog) ExplainQueries(ctx context.Context, f *Filter) (map[string][]string, error) {
	out := map[string][]string{}
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		cp, err := f.compile(conn)
		if err != nil {
			return err
		}
		key := f.Sort.Key
		if key == "" {
			key = "captured_at"
		}
		pq, pa := f.pageQuery(cp, key, nil, DefaultLimit)
		cq, ca := countQuery(f, cp)
		fq, fa, _ := f.facetQuery(cp)
		dq, da := f.dateFacetQuery(cp)
		for name, q := range map[string]struct {
			sql  string
			args []any
		}{"page": {pq, pa}, "count": {cq, ca}, "facets": {fq, fa}, "date": {dq, da}} {
			rows := conn.Query("EXPLAIN QUERY PLAN "+q.sql, q.args...)
			for rows.Next() {
				out[name] = append(out[name], rows.Text(3))
			}
			if err := rows.Err(); err != nil {
				return err
			}
		}
		return nil
	})
	return out, err
}
