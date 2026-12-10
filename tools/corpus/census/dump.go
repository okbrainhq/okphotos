package census

import (
	"fmt"
	"io"
	"os"
	"strings"

	"okphotos/tools/corpus/tiffscan"
)

// Tags whose string values are printed by Dump. Everything else that is ASCII
// (dates, serial numbers, owner names, software paths) is shown by length only,
// so a dump can be pasted into a bug report without leaking private details.
var dumpStrings = map[uint16]bool{
	tiffscan.TagMake: true, tiffscan.TagModel: true, tiffscan.TagUniqueModel: true,
	tiffscan.TagLensMake: true, tiffscan.TagLensModel: true,
}

// Dump writes the IFD structure of a TIFF-based file: roles, tags, types,
// counts and the first values of numeric tags. GPS is never followed.
func Dump(w io.Writer, path string) error {
	fh, err := os.Open(path)
	if err != nil {
		return err
	}
	defer fh.Close()
	st, err := fh.Stat()
	if err != nil {
		return err
	}
	f, err := tiffscan.Parse(fh, st.Size())
	if err != nil {
		return err
	}
	fmt.Fprintf(w, "size %d, %d IFDs\n", st.Size(), len(f.IFDs))
	for _, p := range f.PastEOF {
		fmt.Fprintf(w, "PAST EOF: %s\n", p)
	}
	for _, d := range f.IFDs {
		fmt.Fprintf(w, "%s @%d (%d entries)\n", d.Role, d.Offset, len(d.Entries))
		for _, t := range d.Order {
			e := d.Entries[t]
			fmt.Fprintf(w, "  0x%04x type %2d count %7d", e.Tag, e.Type, e.Count)
			switch {
			case e.Tag == tiffscan.TagGPSIFD || e.Tag == tiffscan.TagMakerNote:
				fmt.Fprintf(w, "  (not shown)")
			case e.Type == tiffscan.TASCII:
				if dumpStrings[e.Tag] {
					fmt.Fprintf(w, "  %q", f.String(e))
				} else {
					fmt.Fprintf(w, "  <ascii %d>", e.Count)
				}
			case e.Tag == tiffscan.TagOpcodeList1 || e.Tag == tiffscan.TagOpcodeList2 || e.Tag == tiffscan.TagOpcodeList3:
				raw, err := f.Raw(e)
				if err == nil {
					ops, _ := tiffscan.ParseOpcodes(raw)
					var names []string
					for _, o := range ops {
						names = append(names, o.Name)
					}
					fmt.Fprintf(w, "  opcodes %v", names)
				}
			case e.Type == tiffscan.TUndefined && e.Count > 16:
				fmt.Fprintf(w, "  <undefined %d>", e.Count)
			default:
				v, err := f.Floats(e)
				if err == nil {
					if len(v) > 20 {
						fmt.Fprintf(w, "  %v …", fmtFloats(v[:20]))
					} else {
						fmt.Fprintf(w, "  %v", fmtFloats(v))
					}
				} else {
					fmt.Fprintf(w, "  (%v)", err)
				}
			}
			fmt.Fprintln(w)
		}
	}
	return nil
}

func fmtFloats(v []float64) string {
	s := make([]string, len(v))
	for i, x := range v {
		s[i] = strings.TrimRight(strings.TrimRight(fmt.Sprintf("%.6f", x), "0"), ".")
	}
	return "[" + strings.Join(s, " ") + "]"
}
