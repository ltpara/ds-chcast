package main

import "strings"

// repeatedFlag collects a flag that may be given more than once. Commas also
// separate values so an INI entry, .env line or environment variable can carry
// a rotation set in one value; base64url publisher keys never contain a comma.
type repeatedFlag []string

func (r *repeatedFlag) String() string {
	return strings.Join(*r, ",")
}

func (r *repeatedFlag) Set(value string) error {
	for _, part := range strings.Split(value, ",") {
		if part = strings.TrimSpace(part); part != "" {
			*r = append(*r, part)
		}
	}
	return nil
}
