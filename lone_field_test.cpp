/* Test and replay tool for the lone-field pairing in lone_fields.h (used by capture_v4l).
 *
 *   lone_field_test                 run the built-in tests (exit status 0 = all passed)
 *   lone_field_test -replay LOG     feed the lone fields recorded in a capture log written
 *                                   with -debug-log ("Debug: lone top field: seq N ...") back
 *                                   through the pairing and print what it makes of them;
 *                                   buffers between the recorded sequence numbers are
 *                                   complete frames
 *   lone_field_test -seq "F T B T T F B B F"
 *                                   feed a sequence by hand: F = complete frame,
 *                                   T/B = lone top/bottom field, '/' = a gap in the driver's
 *                                   sequence numbers (a buffer lost); prints each frame put out
 *
 * The frames are tiny (8 bytes x 8 rows) with every row of a field tagged, so the tests can
 * check which buffer and which field each output row came from. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include "lone_fields.h"

using namespace lonefield;

static const unsigned int W = 8,H = 8;
static int failures = 0;

#define CHECK(c,...) do { if (!(c)) { failures++; fprintf(stderr,"FAIL line %d: ",__LINE__); fprintf(stderr,__VA_ARGS__); fputc('\n',stderr); } } while (0)

/* buffer tag b: top field rows hold 0x10*b+1, bottom field rows 0x10*b+2 (woven layout).
 * For a lone field only the field that arrived carries data, the other rows are black (0). */
struct Buf {
	unsigned char d[W*H];
};

static Buf make_buf(int b,char what,const Layout &L) {
	Buf x; memset(x.d,0,sizeof(x.d));
	for (unsigned int y=0;y < H;y++) {
		bool row_top;
		if (L.woven) row_top = (y & 1) == 0;
		else row_top = (y < H/2) == L.seq_top_first;
		const bool have = what == 'F' || (what == 'T' && row_top) || (what == 'B' && !row_top);
		if (have) memset(x.d + y*W,0x10*b + (row_top ? 1 : 2),W);
	}
	return x;
}

/* row tags of a frame: rows of the top field first, then the bottom field */
static std::string field_rows(const unsigned char *p,const Layout &L,bool top) {
	std::string s;
	char tmp[8];
	for (unsigned int y=0;y < H;y++) {
		bool row_top;
		if (L.woven) row_top = (y & 1) == 0;
		else row_top = (y < H/2) == L.seq_top_first;
		if (row_top != top) continue;
		snprintf(tmp,sizeof(tmp),"%02x",p[y*W]);
		if (!s.empty()) s += ' ';
		s += tmp;
	}
	return s;
}

struct Result {
	Kind kind; uint32_t seq,seq2; std::string top,bottom;
};

/* feed a sequence string; returns every frame put out */
static std::vector<Result> run(const char *seqstr,const Layout &L,bool pairing = true,Pairer *keep = NULL) {
	Pairer local,&pr = keep ? *keep : local;
	std::vector<Result> res;
	std::vector<Buf> bufs;
	uint32_t seq = 0;
	int tag = 1;
	pr.pairing = pairing;
	bufs.reserve(256);
	for (const char *c=seqstr;*c;c++) {
		if (*c == ' ') continue;
		if (*c == '/') { seq++; continue; }
		bufs.push_back(make_buf(tag,*c,L));
		Out out[2];
		int n = pr.feed(bufs.back().d,*c != 'F',*c == 'T',seq,(double)seq / 30.0,L,out);
		for (int i=0;i < n;i++) {
			Result r;
			r.kind = out[i].kind; r.seq = out[i].seq; r.seq2 = out[i].seq2;
			r.top = field_rows(out[i].p,L,true);
			r.bottom = field_rows(out[i].p,L,false);
			res.push_back(r);
		}
		seq++; tag++;
	}
	return res;
}

static void print_results(const std::vector<Result> &r) {
	for (const Result &x : r) {
		if (x.kind == PAIRED_OPPOSITE || x.kind == PAIRED_SAME)
			printf("  seq %u+%u  %-26s top: %s   bottom: %s\n",x.seq,x.seq2,kind_name(x.kind),x.top.c_str(),x.bottom.c_str());
		else
			printf("  seq %-5u  %-26s top: %s   bottom: %s\n",x.seq,kind_name(x.kind),x.top.c_str(),x.bottom.c_str());
	}
}

static void tests(void) {
	Layout L; L.stride = W; L.height = H;	/* woven, top first */

	/* complete frames pass through unchanged */
	{
		auto r = run("F F F",L);
		CHECK(r.size() == 3,"frames: %zu outputs",r.size());
		for (auto &x : r) CHECK(x.kind == FRAME,"frame kind");
		CHECK(r[1].top == "21 21 21 21" && r[1].bottom == "22 22 22 22","frame rows %s / %s",r[1].top.c_str(),r[1].bottom.c_str());
	}
	/* T B: opposite parity pair -> one frame, top from buffer 2, bottom from buffer 3 */
	{
		auto r = run("F T B F",L);
		CHECK(r.size() == 3,"T B: %zu outputs",r.size());
		CHECK(r[1].kind == PAIRED_OPPOSITE && r[1].seq == 1 && r[1].seq2 == 2,"T B kind/seq");
		CHECK(r[1].top == "21 21 21 21" && r[1].bottom == "32 32 32 32","T B rows %s / %s",r[1].top.c_str(),r[1].bottom.c_str());
	}
	/* T T: parity misread (B reported as T) -> woven in arrival order */
	{
		auto r = run("F T T F",L);
		CHECK(r.size() == 3 && r[1].kind == PAIRED_SAME,"T T kind");
		CHECK(r[1].top == "21 21 21 21" && r[1].bottom == "31 31 31 31","T T rows %s / %s",r[1].top.c_str(),r[1].bottom.c_str());
	}
	/* B B: parity misread (T reported as B) -> earlier one becomes the top field */
	{
		auto r = run("F B B F",L);
		CHECK(r.size() == 3 && r[1].kind == PAIRED_SAME,"B B kind");
		CHECK(r[1].top == "22 22 22 22" && r[1].bottom == "32 32 32 32","B B rows %s / %s",r[1].top.c_str(),r[1].bottom.c_str());
	}
	/* B T: opposite parity but bottom first -> still arrival order (earlier = top) */
	{
		auto r = run("B T",L);
		CHECK(r.size() == 1 && r[0].kind == PAIRED_OPPOSITE,"B T kind");
		CHECK(r[0].top == "12 12 12 12" && r[0].bottom == "21 21 21 21","B T rows %s / %s",r[0].top.c_str(),r[0].bottom.c_str());
	}
	/* isolated lone field -> filled in, put out before the next frame, order kept */
	{
		auto r = run("F T F",L);
		CHECK(r.size() == 3,"T alone: %zu outputs",r.size());
		CHECK(r[0].kind == FRAME && r[0].seq == 0,"T alone first");
		CHECK(r[1].kind == FILLED && r[1].seq == 1,"T alone filled");
		CHECK(r[1].top == "21 21 21 21" && r[1].bottom == "21 21 21 21","T alone rows %s / %s",r[1].top.c_str(),r[1].bottom.c_str());
		CHECK(r[2].kind == FRAME && r[2].seq == 2,"T alone next frame");
	}
	/* three lone fields: first two pair, the third is held and filled before the frame */
	{
		auto r = run("T T T F",L);
		CHECK(r.size() == 3,"T T T: %zu outputs",r.size());
		CHECK(r[0].kind == PAIRED_SAME && r[0].seq == 0 && r[0].seq2 == 1,"T T T pair");
		CHECK(r[1].kind == FILLED && r[1].seq == 2,"T T T filled");
		CHECK(r[2].kind == FRAME,"T T T frame");
	}
	/* a gap in the sequence numbers (a buffer the driver could not deliver): no pairing across it */
	{
		auto r = run("T / B F",L);
		CHECK(r.size() == 3,"gap: %zu outputs",r.size());
		CHECK(r[0].kind == FILLED && r[1].kind == FILLED && r[2].kind == FRAME,"gap kinds");
	}
	/* lone field, frame, lone field: two fills */
	{
		auto r = run("T F B",L);
		CHECK(r.size() == 2,"T F B: %zu outputs (B still held)",r.size());
		CHECK(r[0].kind == FILLED && r[1].kind == FRAME,"T F B kinds");
	}
	/* pairing off: every lone field filled at once */
	{
		auto r = run("T T F",L,false);
		CHECK(r.size() == 3 && r[0].kind == FILLED && r[1].kind == FILLED && r[2].kind == FRAME,"pairing off");
	}
	/* a held field whose partner arrives after a frame-size change is dropped from pairing */
	{
		Pairer pr; pr.pairing = true;
		Buf a = make_buf(1,'T',L); Out out[2];
		CHECK(pr.feed(a.d,true,true,0,0,L,out) == 0,"held");
		Layout L2 = L; L2.height = H/2;
		Buf b = make_buf(2,'B',L2);
		int n = pr.feed(b.d,true,false,1,0,L2,out);
		CHECK(n == 0 && pr.held(),"size change: n=%d",n);
	}
	/* bottom-first formats (INTERLACED_BT): the earlier field becomes the bottom field */
	{
		Layout B = L; B.first_top = false;
		auto r = run("T T",B);
		CHECK(r.size() == 1 && r[0].bottom == "11 11 11 11" && r[0].top == "21 21 21 21","BT order rows %s / %s",r[0].top.c_str(),r[0].bottom.c_str());
	}
	/* sequential layout (SEQ_TB): fields are halves */
	{
		Layout S = L; S.woven = false; S.seq_top_first = true;
		auto r = run("B B F T",S);
		CHECK(r.size() == 2 && r[0].kind == PAIRED_SAME,"seq kind");
		CHECK(r[0].top == "12 12 12 12" && r[0].bottom == "22 22 22 22","seq rows %s / %s",r[0].top.c_str(),r[0].bottom.c_str());
		auto f = run("T F",S);
		CHECK(f.size() == 2 && f[0].kind == FILLED && f[0].bottom == "11 11 11 11","seq fill %s",f[0].bottom.c_str());
	}
	/* counters */
	{
		Pairer pr;
		run("F T B T T T F B F",L,true,&pr);
		CHECK(pr.lone == 6 && pr.paired_opposite == 1 && pr.paired_same == 1 && pr.filled == 2,
			"counters lone %lu opp %lu same %lu filled %lu",pr.lone,pr.paired_opposite,pr.paired_same,pr.filled);
	}

	if (failures == 0) printf("lone_field_test: all tests passed\n");
	else printf("lone_field_test: %d failures\n",failures);
}

/* replay the lone fields of a -debug-log capture log */
static int replay(const char *path) {
	FILE *fp = fopen(path,"r");
	if (!fp) { perror(path); return 1; }
	Layout L; L.stride = W; L.height = H;
	Pairer pr;
	Buf frame = make_buf(1,'F',L),top = make_buf(2,'T',L),bot = make_buf(3,'B',L),tmp;
	char line[1024];
	long long last = -1;
	unsigned long frames = 0,out_frames = 0,lines = 0;
	unsigned long run_hist[8] = {0};	/* runs of consecutive lone fields: 1, 2, ... 7+ */
	unsigned int cur_run = 0;
	Out out[2];

	auto end_run = [&]() { if (cur_run) { run_hist[cur_run >= 7 ? 7 : cur_run]++; cur_run = 0; } };
	while (fgets(line,sizeof(line),fp)) {
		const char *p = strstr(line,"Debug: lone ");
		if (!p) continue;
		const bool is_top = strncmp(p + 12,"top",3) == 0;
		const char *q = strstr(p,"seq ");
		if (!q) continue;
		const long long seq = atoll(q + 4);
		lines++;
		if (last >= 0 && seq <= last) {	/* a new stream (sequence restarted) */
			pr.forget(); end_run(); last = -1;
		}
		if (last >= 0 && seq > last + 1) end_run();
		/* the buffers in between were complete frames */
		for (long long s = (last < 0 ? seq : last + 1);s < seq;s++) {
			tmp = frame;
			out_frames += (unsigned long)pr.feed(tmp.d,false,false,(uint32_t)s,0,L,out);
			frames++;
		}
		tmp = is_top ? top : bot;
		out_frames += (unsigned long)pr.feed(tmp.d,true,is_top,(uint32_t)seq,0,L,out);
		cur_run++;
		last = seq;
	}
	end_run();
	fclose(fp);
	if (lines == 0) {
		fprintf(stderr,"%s: no \"Debug: lone ... field\" lines (capture with the debug log option on)\n",path);
		return 1;
	}
	printf("%lu lone fields replayed (%lu complete frames between them)\n",pr.lone,frames);
	printf("paired: %lu (%lu reported with opposite parity, %lu with the same parity); filled in: %lu%s\n",
		pr.paired_opposite + pr.paired_same,pr.paired_opposite,pr.paired_same,pr.filled,pr.held() ? "; 1 still held at the end" : "");
	printf("runs of consecutive lone fields:");
	for (int i=1;i < 8;i++) if (run_hist[i]) printf("  %d%s: %lu",i,i == 7 ? "+" : "",run_hist[i]);
	printf("\n");
	printf("surplus frames written (lone fields as whole frames): %.1f\n",(double)pr.filled * 0.5);
	(void)out_frames;
	return 0;
}

int main(int argc,char **argv) {
	if (argc >= 3 && !strcmp(argv[1],"-replay"))
		return replay(argv[2]);
	if (argc >= 3 && !strcmp(argv[1],"-seq")) {
		Layout L; L.stride = W; L.height = H;
		print_results(run(argv[2],L));
		return 0;
	}
	if (argc > 1) {
		fprintf(stderr,"usage: %s [-replay capture.avi.log | -seq \"F T B T T F\"]\n",argv[0]);
		return 1;
	}
	tests();
	return failures ? 1 : 0;
}
