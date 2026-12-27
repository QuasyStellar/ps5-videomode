/* avweb page: the UI as HTML, rendered once at start in the console language (param 1: 8 = ru, else en). */
#include <stddef.h>
#include <string.h>

#define PAGE_MAX 24576

int sceSystemServiceParamGetInt(int param_id, int *value);

struct sb {
    char *p;
    size_t cap, len;
};

static void cat(struct sb *b, const char *s) {
    size_t n = strlen(s);

    if (b->len + n >= b->cap) n = b->cap - 1 - b->len;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

struct lang {
    const char *html_lang;
    const char *loading, *offline, *unknown, *no_modes;
    const char *hz, *apply, *force_q;
    const char *autoload;
    const char *rb_head, *rb_back, *rb_keep, *sec;
    const char *t_applied, *t_applying, *t_fail, *t_fields, *t_kept;
    const char *e_busy, *e_tmds, *e_adv, *e_unsup, *e_kernel, *e_arg,
               *e_apply, *e_edid, *e_persist;
};

static const struct lang L_RU = {
    "ru",
    "Загрузка…", "нет связи", "неизвестно", "Монитор не сообщил режимы",
    "Гц", "Применить", "Применить принудительно, игнорируя ограничения EDID/TMDS?",
    "Автозапуск",
    "Откат через", "Вернуть назад", "Оставить", "с",
    "Применено", "Применяю…", "Не применилось", "Заполни все поля", "Режим оставлен",
    "занято", "превышен лимит TMDS", "режим не поддерживается монитором",
    "не поддерживается", "ошибка ядра", "неверные параметры",
    "не удалось применить", "монитор не отдал EDID", "не сохранилось",
};

static const struct lang L_EN = {
    "en",
    "Loading…", "offline", "unknown", "The monitor reported no modes",
    "Hz", "Apply", "Force apply, ignoring EDID/TMDS limits?",
    "Autostart",
    "Reverting in", "Revert", "Keep", "s",
    "Applied", "Applying…", "Not applied", "Fill in all fields", "Mode kept",
    "busy", "TMDS limit exceeded", "not supported by the monitor",
    "unsupported", "kernel error", "bad parameters",
    "apply failed", "no EDID from the monitor", "not saved",
};

static char g_page[PAGE_MAX];
static size_t g_page_len;
static const char *g_lang = "en";

static void push_head(struct sb *b, const struct lang *t) {
    cat(b, "<!doctype html><html lang=\"");
    cat(b, t->html_lang);
    cat(b, "\"><head><meta charset=\"utf-8\">"
           "<link rel=\"icon\" type=\"image/png\" href=\"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAgAAAAIACAIAAAB7GkOtAAAFQUlEQVR42u3cQYorIRSG0d+mEMT9L1UER9lAJqEriYZzhm94y+tX9QKdAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAMDrihEcZ8xlCOypt2oIAoB7HyVAAHDvowQIAK5+ZIB9/BmB2x+cZ18AWBXwKeALALc/OOECgN0A51wAsBXgtAsA9gGceQHAJoCTLwDYAXD+BQAAAcDrD9gCAcC5B7sgAAAIgFcesBGGIAAACAAAAuBrF+wFAgCAAAAgAL5zwXYgAAAIAAACAIAAAJAklxGcrrdqCMTPtvgCAEAAABAAAAQAAAEAEAAABAAAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAAEAAABAAAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAABAAAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAAEAAABAAAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAABAAAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAAEAAABAAAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAABMAIAAQAAAEAQAAAEAAABAAAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAAEAAABAAAAQBAAAAQAAAEAAABAEAAAAQAAAEAQAAAEAAABAAAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAAEAAABAAAAQBAAAAQAAAEAAABAEAAAAQAAAEAQAAAEAAABAAAAQBAAAAQAAAEAAABAEAAANjEZQSnG3MZAuALAAABAEAAABAAAATgS3qrhgC2QwAAEAAABMB3LtgLBAAAAQBAAHztgo1AAAAQAK88YBcQAOcebAECAIAAeP0B5x8BsAPg5CMANgGceQHAPoDTLgDYCnDOBQC7AU74bypGsKcxlyHg6scXgG0B5xlfAD4FwNWPACgBuPcRACUA9z4CAO9ppKuN+BEYAAEAQAAg/icaBAAAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAAEAAABAAAAQBAAAAQAAABMAIAAQBAAAAQAAAEAAABAEAAABAAAAQAAAEAQAAAEAAABAAAAQBAAAAQAAAEAAABAOAfLiPgdmOup//eWzUc02MfxQj4wOXFXWQAAcDVLwMQvwHg9jdwEABcRsYOAoBryPBBAHABeQQgAAAIAN49PQgEAAABAG+dHgcCAIAAACAAAAgAAAIAgAAAIAAACADx9+jxOBAAAAQAb514EAgAAAKAd088AgQAFxCGjwDgGsLYEQBcRgZu4NygGAHxh+ld/QgAyICrHwAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAADgTA8r4qP1Bf/MuQAAAABJRU5ErkJggg==\">"
           "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
           "<meta name=\"color-scheme\" content=\"dark\">"
           "<meta name=\"theme-color\" content=\"#0b0d12\">"
           "<title>Video Mode</title><style>"
           ":root{--bg:#0b0d12;--panel:#13161d;--line:rgba(255,255,255,.08);--fg:#f3f5f9;"
           "--dim:#9aa3b2;--soft:#1b2028;--bad:#ff8a8a}"
           "*{box-sizing:border-box}"
           "html,body{height:100%}"
           "body{margin:0;background:var(--bg);color:var(--fg);"
           "font:18px/1.45 system-ui,-apple-system,\"Segoe UI\",sans-serif;-webkit-font-smoothing:antialiased}"
           ".app{display:grid;grid-template-columns:340px minmax(0,1fr);gap:56px;"
           "max-width:1180px;margin:0 auto;padding:56px 48px;min-height:100%}"
           ".side{min-width:0}"
           ".now{font-size:44px;font-weight:300;letter-spacing:-.02em;line-height:1.1;margin-left:-3px;"
           "font-variant-numeric:tabular-nums;white-space:nowrap}"
           ".hz{font-size:44px;font-weight:300;letter-spacing:-.02em;line-height:1.1;color:#9aa3b2;font-variant-numeric:tabular-nums;margin:0 0 0 -3px}"
           ".custom{display:flex;align-items:center;gap:8px;margin-top:44px}"
           ".custom input{width:100%;min-width:0;padding:14px 12px;border-radius:10px;border:1px solid var(--line);"
           "background:#0e1118;color:var(--fg);font:500 20px/1.2 system-ui,sans-serif;text-align:left;"
           "font-variant-numeric:tabular-nums;-moz-appearance:textfield;appearance:textfield}"
           "input::placeholder{color:#4a5264}"
           "input::-webkit-outer-spin-button,input::-webkit-inner-spin-button{-webkit-appearance:none;margin:0}"
           ".op{color:var(--dim);font-size:20px}"
           ".apply{width:100%;min-height:54px;margin-top:12px;border:0;border-radius:10px;background:#eef1f6;"
           "color:#0b0d12;font:600 18px/1 system-ui,sans-serif;cursor:pointer}"
           ".apply:active{transform:translateY(1px)}"
           ".sw{display:flex;align-items:center;justify-content:space-between;gap:14px;margin-top:30px;"
           "padding:14px 16px;border-radius:12px;background:var(--panel);font-size:17px;cursor:pointer}"
           ".sw input{appearance:none;-webkit-appearance:none;margin:0;width:50px;height:28px;"
           "border-radius:999px;background:#252b37;position:relative;cursor:pointer;flex:0 0 auto}"
           ".sw input::after{content:\"\";position:absolute;top:3px;left:3px;width:22px;height:22px;"
           "border-radius:50%;background:#8b93a3;transition:left .15s,background .15s}"
           ".sw input:checked{background:#eef1f6}"
           ".sw input:checked::after{left:25px;background:#12151c}"
           ".list{display:flex;flex-direction:column;gap:2px;overflow:auto;max-height:calc(100vh - 120px);"
           "margin:0 -14px;padding:0 14px}"
           ".row{display:flex;align-items:center;gap:18px;width:100%;padding:14px;border:0;border-radius:12px;"
           "background:transparent;color:var(--fg);font:inherit;text-align:left;cursor:pointer}"
           ".row .r{flex:1;font-size:20px;font-variant-numeric:tabular-nums}"
           ".row .z{font-size:19px;color:#a9b1c0;font-variant-numeric:tabular-nums}"
           ".row .dot{width:8px;height:8px;border-radius:50%;flex:0 0 auto;background:transparent}"
           ".row.cur{background:var(--soft)}"
           ".row.cur .z{color:#d4dae6}"
           ".row.cur .dot{background:#eef1f6}"
           ".row:hover{background:#171b24}"
           ".row:focus-visible,.apply:focus-visible,.sw input:focus-visible{outline:none;box-shadow:0 0 0 2px #eef1f6 inset}"
           ".row.cur:focus-visible{background:#262c37}"
           ".empty{padding:16px 14px;color:var(--dim)}"
           ".list::-webkit-scrollbar{width:8px}"
           ".list::-webkit-scrollbar-thumb{background:#2a3140;border-radius:8px}"
           ".msg{margin-top:10px;font-size:18px;color:var(--dim);min-height:26px}"
           ".msg.ok{color:#cfe9d8}.msg.bad{color:var(--bad)}"
           ".modal{display:none;position:fixed;inset:0;background:rgba(5,7,10,.82);"
           "align-items:center;justify-content:center;padding:22px;z-index:9}"
           ".modal.show{display:flex}"
           ".card{width:min(520px,94vw);background:#151922;border:1px solid #333c4d;border-radius:16px;padding:26px}"
           ".card h3{margin:0;font-size:22px;font-weight:400;color:#f3f5f9}"
                      ".acts{display:flex;gap:10px;flex-wrap:wrap;margin-top:20px}"
           ".acts button{flex:1 1 180px;min-height:58px;border-radius:12px;cursor:pointer;"
           "font:600 17px/1 system-ui,sans-serif;border:1px solid var(--line);background:transparent;color:var(--fg)}"
           ".acts .k{border-color:transparent;background:#eef1f6;color:#0b0d12}"
           "@media(max-width:860px){.app{grid-template-columns:1fr;gap:32px;padding:26px 16px}"
           ".now{font-size:34px}.hz{font-size:34px}.list{max-height:none;margin:0;padding:0}}"
           "</style></head><body><div class=\"app\"><div class=\"side\">"
           "<div class=\"now\" id=\"now\">");
    cat(b, t->loading);
    cat(b, "</div><div class=\"hz\" id=\"hz\"></div><div class=\"msg\" id=\"msg\"></div>"
           "<div class=\"custom\">"
           "<input id=\"w\" type=\"number\" min=\"1\" step=\"1\" inputmode=\"numeric\" placeholder=\"2560\">"
           "<span class=\"op\">×</span>"
           "<input id=\"h\" type=\"number\" min=\"1\" step=\"1\" inputmode=\"numeric\" placeholder=\"1440\">"
           "<span class=\"op\">@</span>"
           "<input id=\"hzi\" type=\"number\" min=\"1\" step=\"any\" inputmode=\"decimal\" placeholder=\"75\">"
           "</div><button class=\"apply\" onclick=\"applyManual()\">");
    cat(b, t->apply);
    cat(b, "</button><label class=\"sw\"><span>");
    cat(b, t->autoload);
    cat(b, "</span><input type=\"checkbox\" id=\"al\" onclick=\"toggleAutoload()\"></label>"
           "</div><div class=\"list\" id=\"list\"></div></div>");

    cat(b, "<div class=\"modal\" id=\"rb\"><div class=\"card\"><h3>");
    cat(b, t->rb_head);
    cat(b, " <b id=\"rbsec\">15</b> ");
    cat(b, t->sec);
    cat(b, "</h3><div class=\"acts\"><button class=\"k\" onclick=\"rollbackNow()\">");
    cat(b, t->rb_back);
    cat(b, "</button><button onclick=\"keepMode()\">");
    cat(b, t->rb_keep);
    cat(b, "</button></div></div></div>");
}

static void push_script(struct sb *b, const struct lang *t) {
    cat(b, "<script>var T={applied:'");
    cat(b, t->t_applied);
    cat(b, "',applying:'");
    cat(b, t->t_applying);
    cat(b, "',fail:'");
    cat(b, t->t_fail);
    cat(b, "',fields:'");
    cat(b, t->t_fields);
    cat(b, "',kept:'");
    cat(b, t->t_kept);
    cat(b, "',noModes:'");
    cat(b, t->no_modes);
    cat(b, "',unknown:'");
    cat(b, t->unknown);
    cat(b, "',offline:'");
    cat(b, t->offline);
    cat(b, "',hz:'");
    cat(b, t->hz);
    cat(b, "',forceQ:'");
    cat(b, t->force_q);
    cat(b, "',err:{E_BUSY:'");
    cat(b, t->e_busy);
    cat(b, "',E_TMDS:'");
    cat(b, t->e_tmds);
    cat(b, "',E_NOT_ADVERTISED:'");
    cat(b, t->e_adv);
    cat(b, "',E_UNSUPPORTED:'");
    cat(b, t->e_unsup);
    cat(b, "',E_KERNEL:'");
    cat(b, t->e_kernel);
    cat(b, "',E_ARG:'");
    cat(b, t->e_arg);
    cat(b, "',E_APPLY:'");
    cat(b, t->e_apply);
    cat(b, "',E_EDID:'");
    cat(b, t->e_edid);
    cat(b, "',E_PERSIST:'");
    cat(b, t->e_persist);
    cat(b, "'}};"
           "function $(i){return document.getElementById(i)}"
           "function say(text,cls){var m=$('msg');m.textContent=text;m.className='msg'+(cls?' '+cls:'');}"
           "function parseKV(s){var o={},m,re=/(\\w+)=([^\\n]*?)(?=\\s+\\w+=|$)/g;"
           "while((m=re.exec(s||'')))o[m[1]]=m[2].trim();return o}"
           "async function api(cmd){var r=await fetch('/api?cmd='+encodeURIComponent(cmd));return await r.text()}"
           "function fmtHz(v){var n=parseFloat(v);if(isNaN(n))return String(v);var r=Math.round(n*100)/100;"
           "var s=String(r);if(s.indexOf('.')>=0)s=s.replace(/0+$/,'').replace(/\\.$/,'');return s}"
           "function parseSpec(spec){var m=(spec||'').match(/(\\d+)x(\\d+)@([0-9.]+)/);"
           "if(!m)return null;return {w:+m[1],h:+m[2],hz:+m[3]}}"
           "function statusSpec(o){if(!o)return '';var s=String(o.live||'').trim();"
           "if(parseSpec(s))return s;var w=parseInt(o.w),h=parseInt(o.h),hz=parseFloat(o.refresh);"
           "if(w>0&&h>0&&!isNaN(hz)&&hz>0)return w+'x'+h+'@'+fmtHz(hz)+' force';"
           "s=String(o.spec||'').trim();return parseSpec(s)?s:''}"
           "var lastStatus=null,applying=false,rbTimer=null,rbLeft=0,rbPrev='',listItems=[];"
           "function curItem(){for(var i=0;i<listItems.length;i++)if(listItems[i].cur)return listItems[i];return null}"
           "function renderNow(){var o=lastStatus,p=parseSpec(statusSpec(o)),it=curItem();"
           "var lp=o&&parseSpec(o.live),hz=lp?lp.hz:(o?parseFloat(o.refresh):NaN);"
           "if(isNaN(hz)&&p)hz=p.hz;"
           "var w=p?p.w:(it?it.w:0),h=p?p.h:(it?it.h:0);"
           "$('now').textContent=(w&&h)?w+' × '+h:T.unknown;"
           "$('hz').textContent=(w&&h&&!isNaN(hz))?fmtHz(hz)+' '+T.hz:'';}"
           "function renderStatus(text){var o=parseKV(text||'');"
           "var ch=!lastStatus||lastStatus.mode!==o.mode||lastStatus.refresh!==o.refresh||"
           "lastStatus.w!==o.w||lastStatus.h!==o.h;"
           "lastStatus=o;renderNow();if(ch)loadList();return o;}"
           "function offline(){lastStatus=null;$('now').textContent=T.offline;$('hz').textContent='';return null}"
           "async function refreshStatus(){try{return renderStatus(await api('status'))}catch(e){return offline()}}"
           "function classify(t){t=t||'';if(/FAIL|E_APPLY|ERR/.test(t))return 'bad';"
           "if(/RESULT PASS|\\bOK\\b/.test(t))return 'ok';if(/\\bACK\\b/.test(t))return 'warn';return 'muted';}"
           "function failText(t){t=t||'';var m=t.match(/E_[A-Z_]+/);"
           "if(!m){var r=t.match(/reason=([a-z_-]+)/i);var mp={tmds:'E_TMDS','not-advertised':'E_NOT_ADVERTISED',"
           "'not_advertised':'E_NOT_ADVERTISED',unsupported:'E_UNSUPPORTED',edid:'E_EDID','edid-tmds':'E_EDID',"
           "busy:'E_BUSY',arg:'E_ARG',persist:'E_PERSIST',apply:'E_APPLY',kernel:'E_KERNEL'};"
           "if(r&&mp[r[1].toLowerCase()])m=[mp[r[1].toLowerCase()]]}"
           "var c=m&&T.err[m[0]];return T.fail+(c?' · '+c:'')}"
           "function specMatchesStatus(spec,o){if(!o||String(o.applying||'')==='1')return false;"
           "var want=parseSpec(spec);if(!want)return false;"
           "var rh=parseFloat(o.refresh);if(isNaN(rh)||Math.abs(rh-want.hz)>0.1)return false;"
           "var ow=parseInt(o.w),oh=parseInt(o.h);"
           "return (!(ow>0)||ow===want.w)&&(!(oh>0)||oh===want.h)}"
           "function safeFallback(o){var s=statusSpec(o);if(s)return s;var it=curItem();"
           "if(it&&it.w&&it.h&&it.hz)return it.w+'x'+it.h+'@'+fmtHz(it.hz)+' force';"
           "return '1920x1080@60'}"
           "function hideRollback(){if(rbTimer){clearInterval(rbTimer);rbTimer=null}rbLeft=0;rbPrev='';"
           "$('rb').className='modal'}"
           "function armRollback(prev,applied){if(!prev||prev===applied)return;rbPrev=prev;rbLeft=15;"
           "$('rbsec').textContent=rbLeft;$('rb').className='modal show';"
           "if(rbTimer)clearInterval(rbTimer);"
           "rbTimer=setInterval(function(){rbLeft--;if(rbLeft<0)rbLeft=0;$('rbsec').textContent=rbLeft;"
           "if(rbLeft<=0){var p=rbPrev;hideRollback();applySpec(p,{armRollback:false})}},1000)}"
           "async function rollbackNow(){var p=rbPrev;hideRollback();if(p)await applySpec(p,{armRollback:false})}"
           "function keepMode(){hideRollback();api('keep').catch(function(){});say(T.kept,'ok')}"
           "async function applySpec(spec,opts){"
           "if(applying)return;opts=opts||{};var arm=opts.armRollback!==false;applying=true;hideRollback();"
           "try{var prev='';if(arm){var cur=null;try{cur=await refreshStatus()}catch(e){cur=lastStatus}"
           "prev=statusSpec(cur)||statusSpec(lastStatus);if(!prev)prev=safeFallback(cur||lastStatus)}"
           "say(T.applying);var text='';var cmd=spec;"
           "if(opts.force&&!/ force\\b/.test(cmd))cmd+=' force';"
           "try{text=await api('apply '+cmd+(arm?'':' noarm'))}"
           "catch(e){say(T.fail,'bad');return}"
           "if(classify(text)==='bad'){say(failText(text),'bad');await refreshStatus();await loadList();return}"
           "var deadline=Date.now()+30000;"
           "while(Date.now()<deadline){await new Promise(function(r){setTimeout(r,1000)});"
           "var o=null;try{o=await refreshStatus()}catch(e){}"
           "if(specMatchesStatus(spec,o)){var p=parseSpec(spec);"
           "say(T.applied+': '+(p?p.w+'×'+p.h+' · '+fmtHz(p.hz)+' '+T.hz:spec),'ok');"
           "await loadList();if(arm)armRollback(prev,spec);return}say(T.applying)}"
           "await refreshStatus();await loadList();say(failText(text),'bad')"
           "}finally{applying=false}}"
           "function applyManual(){var w=$('w').value.trim(),h=$('h').value.trim(),hz=$('hzi').value.trim();"
           "if(!w||!h||!hz){say(T.fields,'bad');return}"
           "var spec=w+'x'+h+'@'+hz;applySpec(spec,{force:confirm(T.forceQ)})}"
           "function renderList(text){var box=$('list');box.innerHTML='';var items=[];"
           "(text||'').split(/\\r?\\n/).forEach(function(line){line=line.trim();"
           "if(!line||line==='OK'||line.indexOf('COUNT ')===0||line.indexOf('ERR')===0)return;"
           "var p=line.split('|');if(p.length<4)return;"
           "items.push({spec:p[0],kind:p[1].trim(),cur:p[3].trim()==='*'})});"
           "items.forEach(function(it){var p=parseSpec(it.spec);"
           "it.w=p?p.w:0;it.h=p?p.h:0;it.hz=p?p.hz:0});"
           "items.sort(function(a,b){if(a.h!==b.h)return b.h-a.h;if(a.w!==b.w)return b.w-a.w;return b.hz-a.hz});"
           "listItems=items;renderNow();"
           "if(!items.length){box.innerHTML='<div class=\"empty\">'+T.noModes+'</div>';return}"
           "items.forEach(function(it){var b=document.createElement('button');"
           "b.className='row'+(it.cur?' cur':'');"
           "b.innerHTML='<span class=\"r\">'+(it.w?it.w+' × '+it.h:it.spec)+'</span>'+"
           "'<span class=\"z\">'+(it.w?fmtHz(it.hz)+' '+T.hz:'')+'</span><i class=\"dot\"></i>';"
           "b.onclick=function(){applySpec(it.spec,{force:it.kind==='force'})};box.appendChild(b)})}"
           "async function loadList(){try{renderList(await api('list'))}"
           "catch(e){$('list').innerHTML='<div class=\"empty\">'+T.offline+'</div>'}}"
           "async function loadAutoload(){var b=$('al');try{var t=await api('autoload status');"
           "b.checked=/autoload=1/.test(t||'')}catch(e){b.checked=false}}"
           "async function toggleAutoload(){var b=$('al');"
           "try{await api('autoload '+(b.checked?'on':'off'))}catch(e){}await loadAutoload()}"
           "refreshStatus();loadList();loadAutoload();setInterval(refreshStatus,4000);"
           "</script></body></html>");
}

static void build(char *dst, size_t *len, const struct lang *t) {
    struct sb b;

    b.p = dst;
    b.cap = PAGE_MAX;
    b.len = 0;
    b.p[0] = '\0';
    push_head(&b, t);
    push_script(&b, t);
    *len = b.len;
}

/* Console system language (locale id 8 = ru-RU); no user-facing switch. */
const char *avweb_lang_code(void) {
    return g_lang;
}

/* Rendered once at startup, so serving a request never allocates. */
void avweb_page_init(void) {
    int id = -1;

    if (sceSystemServiceParamGetInt(1, &id) == 0 && id == 8) g_lang = "ru";
    build(g_page, &g_page_len, g_lang[0] == 'r' ? &L_RU : &L_EN);
}

const char *avweb_page(size_t *len) {
    *len = g_page_len;
    return g_page;
}
