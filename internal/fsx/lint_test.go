package fsx

import (
	"go/ast"
	"go/parser"
	"go/token"
	"io/fs"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

// fsxImportPath is this package's import path.
const fsxImportPath = "okphotos/internal/fsx"

// TestLintRootPathsStayInFsx enforces the rule of the package documentation over every non-test
// Go file of the module outside internal/fsx: root paths stay opaque, so nothing but fsx can
// open, create, rename or remove a path under a storage root.
func TestLintRootPathsStayInFsx(t *testing.T) {
	root := moduleRoot(t)
	self, _ := filepath.Abs(".")
	n := 0
	err := filepath.WalkDir(root, func(p string, e fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if e.IsDir() {
			name := e.Name()
			if p != root && (strings.HasPrefix(name, ".") || name == "testdata" || name == "build" || name == "var" ||
				name == "node_modules" || p == self) {
				return filepath.SkipDir
			}
			if p != root {
				if _, err := os.Stat(filepath.Join(p, "go.mod")); err == nil {
					return filepath.SkipDir // another module
				}
			}
			return nil
		}
		if !strings.HasSuffix(p, ".go") || strings.HasSuffix(p, "_test.go") {
			return nil
		}
		src, err := os.ReadFile(p)
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(root, p)
		problems, err := lintSource(rel, src)
		if err != nil {
			t.Errorf("%s: %v", rel, err)
		}
		for _, pr := range problems {
			t.Errorf("%s", pr)
		}
		n++
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if n < 10 {
		t.Fatalf("only %d files linted; is the module root right (%s)?", n, root)
	}
	t.Logf("%d files linted", n)
}

func moduleRoot(t *testing.T) string {
	dir, err := filepath.Abs(".")
	if err != nil {
		t.Fatal(err)
	}
	for {
		if b, err := os.ReadFile(filepath.Join(dir, "go.mod")); err == nil && strings.Contains(string(b), "module okphotos") {
			return dir
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			t.Fatal("go.mod of module okphotos not found")
		}
		dir = parent
	}
}

// forbiddenLiterals may appear only inside fsx: they name the on-root layout.
var forbiddenLiterals = []string{MarkerDir, MarkerFormat}

// lintSource applies the four rules to one file.
func lintSource(filename string, src []byte) ([]string, error) {
	fset := token.NewFileSet()
	f, err := parser.ParseFile(fset, filename, src, parser.SkipObjectResolution)
	if err != nil {
		return nil, err
	}
	var out []string
	report := func(pos token.Pos, rule int, msg string) {
		out = append(out, fset.Position(pos).String()+": fsx lint rule "+strconv.Itoa(rule)+": "+msg)
	}
	fsxName := ""
	importsUnsafe := false
	var unsafePos token.Pos
	for _, im := range f.Imports {
		path, _ := strconv.Unquote(im.Path.Value)
		switch path {
		case fsxImportPath:
			fsxName = "fsx"
			if im.Name != nil {
				fsxName = im.Name.Name
				if fsxName == "." {
					report(im.Pos(), 1, "dot import of fsx hides which names come from it")
				}
			}
		case "unsafe":
			importsUnsafe, unsafePos = true, im.Pos()
		}
	}
	if fsxName != "" && importsUnsafe {
		report(unsafePos, 4, "a file that imports fsx must not import unsafe")
	}
	ast.Inspect(f, func(n ast.Node) bool {
		switch x := n.(type) {
		case *ast.SelectorExpr:
			if id, ok := x.X.(*ast.Ident); ok && fsxName != "" && id.Name == fsxName && x.Sel.Name == "ParseRootPath" {
				report(x.Pos(), 1, "fsx.ParseRootPath outside tests: root paths come from UnmarshalText/JSON")
			}
		case *ast.CallExpr:
			if sel, ok := x.Fun.(*ast.SelectorExpr); ok && fsxName != "" &&
				(sel.Sel.Name == "MarshalText" || sel.Sel.Name == "AppendText") {
				report(x.Pos(), 2, sel.Sel.Name+" called directly in a file that imports fsx: it yields a root path as text")
			}
		case *ast.BasicLit:
			if x.Kind != token.STRING {
				return true
			}
			s, err := strconv.Unquote(x.Value)
			if err != nil {
				return true
			}
			for _, lit := range forbiddenLiterals {
				if strings.Contains(s, lit) {
					report(x.Pos(), 3, "literal "+strconv.Quote(lit)+" names the on-root layout; use fsx helpers")
				}
			}
			if fsxName != "" && strings.Contains(s, partInfix) {
				report(x.Pos(), 3, "literal \".part-\" in a file that imports fsx; use fsx.PartName / ParsePartName")
			}
		}
		return true
	})
	return out, nil
}

// The linter catches each kind of violation and passes clean code.
func TestLintRules(t *testing.T) {
	clean := `package x
import (
	"encoding/json"
	"os"
	"okphotos/internal/fsx"
)
type Config struct{ Working fsx.RootPath ` + "`json:\"working\"`" + ` }
func f(b []byte, v fsx.Volume) error {
	var c Config
	if err := json.Unmarshal(b, &c); err != nil { return err }
	os.ReadFile("/home/me/.config/x")
	return v.Put("2026/x.jpg", nil, 0, time.Time{})
}`
	if p, err := lintSource("clean.go", []byte(clean)); err != nil || len(p) != 0 {
		t.Fatalf("clean code flagged: %v %v", p, err)
	}
	// A file without fsx may use its own temp names (tools do).
	if p, _ := lintSource("tool.go", []byte(`package x; var s = ".x.part-*"`)); len(p) != 0 {
		t.Fatal(p)
	}
	for _, c := range []struct {
		rule int
		src  string
	}{
		{1, `package x; import "okphotos/internal/fsx"; func f() { fsx.ParseRootPath("/mnt/x") }`},
		{1, `package x; import r "okphotos/internal/fsx"; var g = r.ParseRootPath`},
		{1, `package x; import . "okphotos/internal/fsx"; var g Root`},
		{2, `package x; import ("os"; "okphotos/internal/fsx"); func f(p fsx.RootPath) { b, _ := p.MarshalText(); os.Create(string(b)) }`},
		{3, `package x; import "os"; func f(root string) { os.ReadFile(root + "/.okphotos/root.json") }`},
		{3, "package x; var s = `okphotos-root`"},
		{3, `package x; import "okphotos/internal/fsx"; var _ fsx.Root; var s = ".a.part-1"`},
		{4, `package x; import ("unsafe"; "okphotos/internal/fsx"); func f(p fsx.RootPath) string { return *(*string)(unsafe.Pointer(&p)) }`},
	} {
		p, err := lintSource("bad.go", []byte(c.src))
		if err != nil {
			t.Fatal(err)
		}
		want := "rule " + strconv.Itoa(c.rule) + ":"
		found := false
		for _, s := range p {
			if strings.Contains(s, want) {
				found = true
			}
		}
		if !found {
			t.Errorf("rule %d not caught in %s (got %v)", c.rule, c.src, p)
		}
	}
}
