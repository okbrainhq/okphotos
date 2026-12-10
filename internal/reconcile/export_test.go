package reconcile

// SetDeepHook installs a function called after each file of a deep verify is durably recorded
// (tests: kill points). nil removes it.
func SetDeepHook(fn func(rel string)) { deepHook = fn }
