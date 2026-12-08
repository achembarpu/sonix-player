package sonixtransfer

import (
	"bytes"
	"mime/multipart"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

const testHost = "r1.fixture.ts.net"

func request(s *Share, method, path string) *httptest.ResponseRecorder {
	r := httptest.NewRequest(method, "https://"+testHost+path, nil)
	w := httptest.NewRecorder()
	s.ServeHTTP(w, r)
	return w
}

func upload(s *Share, name, content, origin string) int {
	var body bytes.Buffer
	writer := multipart.NewWriter(&body)
	part, _ := writer.CreateFormFile("file", name)
	_, _ = part.Write([]byte(content))
	_ = writer.Close()
	r := httptest.NewRequest("POST", "https://"+testHost+"/upload", &body)
	r.Header.Set("Origin", origin)
	r.Header.Set("Content-Type", writer.FormDataContentType())
	w := httptest.NewRecorder()
	s.ServeHTTP(w, r)
	return w.Code
}

func TestInbox(t *testing.T) {
	dir := t.TempDir()
	outside := filepath.Join(t.TempDir(), "outside")
	if err := os.WriteFile(outside, []byte("off limits"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(outside, filepath.Join(dir, "link")); err != nil {
		t.Fatal(err)
	}
	s, err := Open(dir, testHost)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	origin := "https://" + testHost
	if got := upload(s, "Björk.flac", "fixture bytes", origin); got != 303 {
		t.Fatal(got)
	}
	if got := upload(s, "Björk.flac", "overwrite", origin); got != 409 {
		t.Fatal(got)
	}
	if got := upload(s, "blocked", "contents", "https://other.invalid"); got != 403 {
		t.Fatal(got)
	}
	if got := upload(s, "../blocked", "contents", origin); got != 400 {
		t.Fatal(got)
	}
	if got := request(s, "GET", "/download?name=link"); got.Code != 404 {
		t.Fatal(got.Code)
	}
	if got := request(s, "GET", "/download?name=Bj%C3%B6rk.flac"); got.Code != 200 || got.Body.String() != "fixture bytes" {
		t.Fatal(got.Code)
	}
	if got := request(s, "GET", "/"); got.Code != 200 || !strings.Contains(got.Body.String(), "Björk.flac") || strings.Contains(got.Body.String(), ">link<") {
		t.Fatal(got.Code)
	}
}
