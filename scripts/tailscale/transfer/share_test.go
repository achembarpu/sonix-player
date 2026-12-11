package sonixtransfer

import (
	"bytes"
	"encoding/json"
	"mime/multipart"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

const testHost = "r1.fixture.ts.net"
const origin = "https://" + testHost
const fixturePage = "<!doctype html><title>Shared Sonix browser page</title>"

func serve(s *Share, r *http.Request) *httptest.ResponseRecorder {
	w := httptest.NewRecorder()
	s.ServeHTTP(w, r)
	return w
}

func request(s *Share, endpoint, card string) *httptest.ResponseRecorder {
	return serve(s, httptest.NewRequest("GET", origin+endpoint+"?path="+url.QueryEscape(card), nil))
}

func change(s *Share, endpoint string, fields url.Values, from string) int {
	r := httptest.NewRequest("POST", origin+endpoint, strings.NewReader(fields.Encode()))
	r.Header.Set("Origin", from)
	r.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	return serve(s, r).Code
}

func upload(s *Share, dir, name, content string) int {
	var body bytes.Buffer
	writer := multipart.NewWriter(&body)
	_ = writer.WriteField("path", dir)
	part, _ := writer.CreateFormFile("files[]", name)
	_, _ = part.Write([]byte(content))
	_ = writer.Close()
	r := httptest.NewRequest("POST", origin+"/upload", &body)
	r.Header.Set("Origin", origin)
	r.Header.Set("Content-Type", writer.FormDataContentType())
	return serve(s, r).Code
}

func TestTransferBrowser(t *testing.T) {
	dir := t.TempDir()
	outside := t.TempDir()
	if err := os.WriteFile(filepath.Join(outside, "fixture"), []byte("off limits"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(outside, filepath.Join(dir, "link")); err != nil {
		t.Fatal(err)
	}
	s, err := Open(dir, testHost, []byte(fixturePage))
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()

	if got := request(s, "/", ""); got.Code != 200 || got.Body.String() != fixturePage {
		t.Fatal("the browser must get the supplied Sonix page")
	}
	if got := serve(s, httptest.NewRequest("GET", "https://elsewhere.invalid/", nil)); got.Code != 421 {
		t.Fatal("accepted foreign host", got.Code)
	}
	folder := browserRoot + "/Music"
	if got := change(s, "/create", url.Values{"path": {folder}}, origin); got != 204 {
		t.Fatal("create", got)
	}
	if got := upload(s, folder+"/", "Björk.flac", "fixture bytes"); got != 204 {
		t.Fatal("upload", got)
	}
	if got := upload(s, folder, "Björk.flac", "overwrite"); got != 409 {
		t.Fatal("overwrote a file", got)
	}
	if got := upload(s, folder, "../blocked", "contents"); got != 400 {
		t.Fatal("accepted a path as a filename", got)
	}
	if got := upload(s, browserRoot+"/link/", "blocked", "contents"); got != 400 {
		t.Fatal("wrote through a symbolic link", got)
	}
	if got := request(s, "/download", browserRoot+"/link/fixture"); got.Code != 404 {
		t.Fatal("read through a symbolic link", got.Code)
	}
	if got := request(s, "/list", browserRoot+"/../"); got.Code != 404 {
		t.Fatal("listed outside the card", got.Code)
	}
	list := request(s, "/sonix-list", folder+"/")
	var files []struct {
		Path string `json:"path"`
		Name string `json:"name"`
		Size *int   `json:"size"`
	}
	if err := json.Unmarshal(list.Body.Bytes(), &files); err != nil || len(files) != 1 ||
		files[0].Name != "Björk.flac" || files[0].Path != folder+"/Björk.flac" || files[0].Size == nil || *files[0].Size != 13 {
		t.Fatal("incompatible browser listing", list.Code, list.Body.String())
	}
	if got := request(s, "/download", files[0].Path); got.Code != 200 || got.Body.String() != "fixture bytes" {
		t.Fatal("download", got.Code, got.Body.String())
	}
	if got := change(s, "/delete", url.Values{"path": {folder}}, "https://elsewhere.invalid"); got != 403 {
		t.Fatal("accepted foreign origin", got)
	}
	if got := change(s, "/delete", url.Values{"path": {browserRoot}}, origin); got != 400 {
		t.Fatal("allowed deletion of the card root", got)
	}
	newPath := browserRoot + "/track.flac"
	if got := change(s, "/move", url.Values{"oldPath": {files[0].Path}, "newPath": {newPath}}, origin); got != 204 {
		t.Fatal("move", got)
	}
	if got := request(s, "/download", newPath); got.Code != 200 || got.Body.String() != "fixture bytes" {
		t.Fatal("moved file changed", got.Code, got.Body.String())
	}
	if got := change(s, "/delete", url.Values{"path": {folder}}, origin); got != 204 {
		t.Fatal("delete", got)
	}
	if got := request(s, "/list", folder); got.Code != 404 {
		t.Fatal("removed folder still listed", got.Code)
	}
}
