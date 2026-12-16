// Demonstrate the TEA core: update(Msg) -> Cmds, asserted directly.
#include <cstdio>
#include <string>
#include <vector>
#include "toe/term/update.hpp"
using namespace toe;
static int fails=0;
void ok(bool c,const char*n){ printf("%s %s\n",c?"ok  ":"FAIL",n); if(!c)fails++; }
std::string writes(const Cmds&cs){ std::string s; for(auto&c:cs) if(auto*w=std::get_if<WriteChild>(&c)) s+=w->bytes; return s; }
int main(){
  term::Config cfg; term::Model m{cfg, Extent{80,24}};
  // ChildOutput with a DA1 query -> a WriteChild reply Cmd (pure).
  ok(writes(term::feed_output(m,"\x1b[c"))=="\x1b[?65;1;4;6;9;15;22;17;18;21;28;52c", "feed_output DA1 -> WriteChild reply");
  // OSC 2 title -> SetTitle Cmd.
  { Cmds c=term::feed_output(m,"\x1b]2;hello\x07"); bool t=false;
    for(auto&x:c) if(auto*s=std::get_if<SetTitle>(&x)) t=(s->title=="hello");
    ok(t,"feed_output OSC2 -> SetTitle(hello)"); }
  // OSC 52 clipboard -> SetClipboard Cmd (base64 "hi"=aGk=).
  { Cmds c=term::feed_output(m,"\x1b]52;c;aGk=\x07"); bool t=false;
    for(auto&x:c) if(auto*s=std::get_if<SetClipboard>(&x)) t=(s->text=="hi");
    ok(t,"feed_output OSC52 -> SetClipboard(hi)"); }
  // BEL -> RingBell Cmd.
  { Cmds c=term::feed_output(m,"\x07"); bool t=false;
    for(auto&x:c) if(std::holds_alternative<RingBell>(x)) t=true;
    ok(t,"feed_output BEL -> RingBell"); }
  // Config is not decorative: the Model must apply it to the Screen.
  { term::Config c; c.scrollback_lines=64;
    term::Model s{c, Extent{80,24}};
    ok(s.screen.max_history()==64, "Config.scrollback_lines reaches the Screen");
    // Overflow the cap and confirm history is actually bounded by it.
    for(int i=0;i<300;++i) (void)term::feed_output(s,"x\r\n");
    ok(s.screen.history_rows()<=64, "scrollback honours the configured cap"); }
  // UTF-8 word separators are decoded, not passed through as bytes.
  ok(term::decode_utf8("a\xC3\xA9\xE2\x82\xAC")==std::u32string{U'a',U'\u00e9',U'\u20ac'},
     "decode_utf8 handles 2- and 3-byte sequences");
  ok(term::decode_utf8("a\xFF\x80z")==std::u32string{U'a',U'z'},
     "decode_utf8 skips malformed bytes");
  // Notifications: OSC 9 (iTerm2), OSC 777;notify, OSC 99 (kitty).
  { auto notes=[&](std::string_view b){ std::vector<Notify> v; for(auto&x:term::feed_output(m,b)) if(auto*n=std::get_if<Notify>(&x)) v.push_back(*n); return v; };
    auto v=notes("\x1b]9;build done\x07");
    ok(v.size()==1 && v[0].title=="build done" && v[0].body.empty(), "OSC 9 text -> Notify (body as title)");
    v=notes("\x1b]777;notify;Make;all 42 targets\x1b\\");
    ok(v.size()==1 && v[0].title=="Make" && v[0].body=="all 42 targets", "OSC 777;notify;title;body");
    v=notes("\x1b]99;;Hello world\x1b\\");
    ok(v.size()==1 && v[0].title=="Hello world" && v[0].id.empty(), "OSC 99 one-shot title");
    v=notes("\x1b]99;i=1:d=0;Hello\x1b\\");
    ok(v.empty(), "OSC 99 d=0 holds the notification");
    v=notes("\x1b]99;i=1:d=0:p=body;This is \x1b\\");
    ok(v.empty(), "OSC 99 still chunking");
    v=notes("\x1b]99;i=1:p=body:u=2:o=unfocused:w=5000;Y29vbA==\x1b\\");   // not e=1: literal
    ok(v.size()==1 && v[0].id=="1" && v[0].title=="Hello" && v[0].body=="This is Y29vbA==" && v[0].urgency==2 &&
       v[0].when==Notify::When::unfocused && v[0].expire_ms==5000, "OSC 99 chunks join, with u/o/w");
    v=notes("\x1b]99;i=2:e=1;aGk=\x1b\\");
    ok(v.size()==1 && v[0].title=="hi", "OSC 99 e=1 base64 payload");
    v=notes("\x1b]99;i=3;a\x01" "b\x7f" "c\x1b\\");
    ok(v.size()==1 && v[0].title=="abc", "notification text drops C0 controls");
    v=notes("\x1b]99;i=3:p=close;\x1b\\");
    ok(v.size()==1 && v[0].close && v[0].id=="3", "OSC 99 p=close");
    ok(notes("\x1b]99;p=close;\x1b\\").empty(), "OSC 99 close without an id is a no-op");
    ok(notes("\x1b]99;i=4:p=icon:e=1;aGk=\x1b\\").empty(), "OSC 99 unknown payload type ignored");
    ok(writes(term::feed_output(m,"\x1b]99;i=q:p=?;\x1b\\"))=="\x1b]99;i=q:p=?;p=title,body,?:o=always,unfocused,invisible:u=0,1,2:w=1\x1b\\",
       "OSC 99 p=? reports what is supported");
    ok(notes("\x1b]9;4;1;50\x07").empty(), "OSC 9;4 is progress, not a notification");
    ok(notes("\x1b]9;9;\"C:\\x\"\x07").empty() && m.working_dir=="C:\\x", "OSC 9;9 is a working directory"); }
  // Progress: OSC 9;4;state;percent, reported when it changes.
  { auto prog=[&](std::string_view b){ std::vector<Progress> v; for(auto&x:term::feed_output(m,b)) if(auto*p=std::get_if<Progress>(&x)) v.push_back(*p); return v; };
    auto v=prog("\x1b]9;4;1;42\x07");
    ok(v.size()==1 && m.progress.state==Progress::State::normal && m.progress.percent==42, "OSC 9;4;1;42 sets 42%");
    v=prog("\x1b]9;4;1;42\x07");
    ok(v.empty(), "the same progress again: no effect");
    v=prog("\x1b]9;4;3\x07");
    ok(v.size()==1 && v[0].state==Progress::State::indeterminate, "OSC 9;4;3 indeterminate");
    v=prog("\x1b]9;4;2;250\x07");
    ok(v.size()==1 && v[0].state==Progress::State::error && v[0].percent==100, "error, percent clamped");
    v=prog("\x1b]9;4;0\x07");
    ok(v.size()==1 && v[0].state==Progress::State::none && m.progress==Progress{}, "OSC 9;4;0 clears");
    ok(prog("\x1b]9;4;7;1\x07").empty(), "unknown progress state ignored"); }
  // Random OSC 9 / 99 / 777 bodies (sanitizers watch): nothing crashes, every
  // notification that comes out has a title and no control bytes.
  { std::uint64_t s=0x9e3779b97f4a7c15ull; auto rnd=[&]{ s^=s<<13; s^=s>>7; s^=s<<17; return s; };
    const char *pre[]={"9;","99;","777;notify;","9;4;"};
    const char alpha[]="ipdeuowcan=:;,-01249?_abcxyz\x01\x7f\xc3\xa9 ";
    bool sane=true;
    for(int k=0;k<20000;++k){
      std::string b="\x1b]"; b+=pre[rnd()%4];
      const int len=static_cast<int>(rnd()%40);
      for(int j=0;j<len;++j) b+=alpha[rnd()%(sizeof alpha-1)];
      b+=(rnd()&1)?"\x07":"\x1b\\";
      for(auto&x:term::feed_output(m,b)) if(auto*n=std::get_if<Notify>(&x)){
        if(!n->close && n->title.empty()) sane=false;
        for(char ch:n->title+n->body) if(static_cast<unsigned char>(ch)<0x20||ch==0x7f) sane=false; } }
    ok(sane && m.notify_pending.size()<=16, "random notification bodies: titled, no controls, bounded"); }
  printf(fails?"%d TEA test(s) failed\n":"all TEA tests passed\n",fails);
  return fails?1:0;
}
