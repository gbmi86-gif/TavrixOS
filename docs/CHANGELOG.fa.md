# تاریخچه‌ی نسخه‌ها — TavrixOS

نسخه‌گذاری: major.minor — minor با هر مایل‌ستون عملکردی که به کرنل اضافه
می‌شود بالا می‌رود. متن کامل معماری در `docs/ARCHITECTURE.fa.md` و سابقه‌ی
باگ‌ها در `docs/BUGS.fa.md`.

## 0.2 — 2026-11-29

- **ramfs درون‌حافظه‌ای** (`fs/ramfs.c`): دایرکتوری مسطح با بلوک‌های نام‌دار
  روی heap کرنل؛ put (create/overwrite با krealloc)، get (پوینتر مستقیم)،
  delete و لیست slot-مرتب؛ سقف ۱۶ slot / 64KiB محتوا.
- **seed بوت**: سه فایل متنی از kernel.c — `readme.txt`، `demo.txt` و
  `sysinfo` تولیدشده‌ی زنده؛ لاگ `[fs] ramfs: 3 files seeded, 471 B of 64 KiB cap`.
- **فرمان‌های جدید شل**: `ls` / `cat <file>` / `write <file> <text>` /
  `rm <file>` + خطوط help.
- **تست ۱۸**: `ramfs create/read/write/delete` — overwrite، اعتبارسنجی نام،
  byte cap و پرکردن کامل slots؛ verdict به `18 passed` رسید.
- **BUG-004** (کست ناسازگار struct در `ramfs_at`) در همین نسخه کشف و بسته شد.
- هارنس تست شل از QMP: `scripts/qmp_shell_test.py` (تایپ کلیدبه‌کلید؛ یافته‌ی
  سرریز صف ۸۰۴۲ در burst تزریق، در BUGS.fa.md).
- نسخه به یک ثابت مرکزی `TAVRIX_VERSION` در `kernel/kernel.h` منتقل شد —
  بنر بوت، اسپلش، تایتل‌بار و status bar همه از همان expand می‌کنند.

## 0.1 — 2026-11 (اولین نسخه‌ی کامل)

- زنجیره‌ی بوت دوردی stage1/stage2 (HDD + El Torito CD) تا long mode،
  مستقل از بوت‌لودر؛ VBE 800×600 از stage2.
- pmm / vmm / heap / slab؛ GDT (سگمنت‌های یوزر + TSS) / IDT / PIC.
- مهاجرت تیک به LAPIC/IO-APIC با کالیبراسیون؛ SMP با INIT/SIPI از MADT.
- scheduler fair-share (vruntime/weight) + threads/process/session/group.
- pmitc IPC (pack/ack/track) + uuid v4؛ crypto: sha256/512، hmac، ed25519،
  crc32.
- PS/2 کیبورد + ماوس با مکان‌نمای گرافیکی، درگ پنجره و پاپ‌آپ.
- دسکتاپ + شل + ۱۷ تست خودکار دو فازی (`ALL TESTS PASSED`).

## 0.3 — 2026-11-29

- **درایور ATA PIO** (`fs/ata.c`): اولین بلوک‌دستگاه واقعی کرنل — primary
  master، LBA28، polling خالص؛ هر فرمان ۱ سکتور با حلقه‌ی paced word.
- **TavrixFS ماندگار روی دیسک** (`fs/diskfs.c`): ناحیه‌ی LBA 0x11000 تا انتهای
  تصویر ≈ ۳۰MB؛ چیدمان slot-based `[sb][dir][64 slot ثابت]` — بدون bitmap روی
  دیسک؛ همه‌ی IO از بافر bounce استاتیک + readback verify.
- **لایه‌ی store** (`fs/store.c`): یک API برای شل و تست‌ها؛ بک‌اند disk با
  fallback به ramfs؛ seed هوشمند (فقط روی فرمت اولیه) و sysinfo زنده هر بوت.
- **شل روی store**: ls/cat/write/rm حالا روی فایل‌های ماندگار کار می‌کنند؛
  فایل‌ها بین بوت‌ها می‌مانند — دیگر نیازی به حذف دستی نیست.
- **تست ۱۹**: `diskfs persistence on ATA image` (put → remount → get، skip روی
  ماشین بدون دیسک) — verdict: **19 passed**.
- **تأیید واقعی persistence**: `scripts/qmp_disk_test.py` — write →
  system_reset → بوت دوم → فایل سر جایش (4 file(s) در لاگ).
- نسخه‌ی 0.2→0.3؛ سه باگ در مسیر این مایل‌ستون کشف و بسته شد (BUG-005/006/007).

## 0.4 — 2026-11-29

- **TFSD** — بازطراحی کامل فایل‌سیستم دیسک با امضای اختصاصی **«1HrL»**:
  - **سوپربلاک** با CRC32 و نسخه‌ی آینه‌ای (بلاک 0 + 1).
  - **بلاک 4KiB** (هم‌تراز LBA) به‌جای سکتورهای خام.
  - **جدول inode** (256 × 128B) با 12 مستقیم + 1 غیرمستقیم (~4MB/فایل)
    و چکسام به‌ازای هر اینود.
  - **دایرکتوری‌ها به‌صورت فایل dirent** با NAME_MAX 255 و **مسیر تا
    255 کاراکتر**؛ شل: `ls [path]`، `mkdir`، `rmdir`.
  - **چکسام چندلایه**: سوبلاک/اینود/هدر ژورنال + CRC محتوا در get().
  - **ژورنالینگ redo (WAL)** با رکورد commit و replay در mount.
  - تخصیص با بیت‌مپ «مشتق از inode ها» — بدون بیت‌مپ روی دیسک.
- TavrixFS نسخه‌ی slot-based (0.3) بازنشسته شد؛ تصاویر با فرمت قدیمی در
  اولین بوت 0.4 به‌صورت خودکار به TFSD فرمت می‌شوند (فایل‌های قبلی از
  دست می‌روند — تغییر فرمت).
- تست ۱۹ → «tfsd durability on ATA image»: مسیر تو در تو، نام/مسیر طولی
  (100/200 کاراکتر)، رد مسیر 300، **replay ژورنال بعد از شبیه‌سازی
  crash**، قرنطینه اینود فسادی + حذف dirent یتیم.
- تأیید QMP: write → system_reset → بوت دوم → `keep` ماندگار (5 entries).
- سه باگ در مسیر این مایل‌ستون کشف و بسته شد (BUG-008/009/010).

## 0.5 — 2026-11-29

- **پوشه‌ی drivers/** — فریم‌ورک کامل درایور:
  - مدیر درایور + لودر (`drvman.c`)، مدیر دستگاه (`devmgr.c`)،
    شمارنده‌ی PCI با اسکن multi-function (`pci.c`)، **لایه بلوک**
    (`blkdev.c`)، درخت سخت‌افزار (`devtree.c`).
  - درایورها: ata (بلوکی)، serial، monitor (display)، **net/e1000**
    (شناسایی PCI + نگاشت MMIO + خواندن MAC و وضعیت لینک)، sata/ahci و
    usb (پروب صادقانه؛ در ماشین پیش‌فرض غایب).
  - فرمان جدید شل: `drivers` (رندر از مسیر ui_term_print).
  - `ksprintf/kvsprintf` به kprintf اضافه شد (رندر خطی برای درخت).
- تست ۲۰: «drivers: pci scan + devtree + block passthrough» — عبور
  داده از لایه بلوک == مسیر خام ATA + شمارش‌های رجیستری/PCI.
- `scripts/net_demo.py`: بوت با `-nic user,model=e1000`، تایپ
  `drivers`، اسکرین‌شات — تأیید MAC 52:54:00:12:34:56 و link up.
- سه هشدار بیلد WSL (با -Werror) رفع شد: بازنویسی بافر ۳۰۰/۲۵۶ در تست
  ۱۹، ternary همیشه-true در tfsd_list، تابع بی‌استفاده در store.c — و
  `-Werror` به هر دو سیستم بیلد اضافه شد (بلافاصله یک discard-qualifiers
  واقعی هم گرفت).

## 0.6 — 2026-11-29

- **Ring 3 + syscall** (اولین userland واقعی):
  - دروازه‌ی int 0x80 با DPL=3 (استاب isr128 + attr 0xEE).
  - TSS.rsp0 پ-تسک در sched_finish_switch؛ GDT از قبل سگمنت‌های
    user (0x18/0x20) داشت.
  - thread_create_user: فریم iret ریگ3 + user_iret_trampoline
    (finish_switch قبل از iretq — وگرنه rq_lock قفل می‌ماند).
  - user/uload.c: لود باینری فلت از بایت 48MiB ایمیج با صفحات USER.
  - user/hello.c: اولین برنامه‌ی کاربر — write/uptime/exit(0).
  - تسک‌های ring3 به CPU0 پین می‌شوند (AP ها TSS ندارند).
  - فیکس U/S جداول میانیِ بوت‌ساخته (BUG-012).
- تست ۲۱: «usermode: ring-3 hello via int 0x80» — شواهد CPL3 در
  فریمِ ذخیره‌شده + کد خروج 0.
- ایمیج: سرآیند TVRU در بایت 48MiB (verify_layout چک می‌کند)؛
  CMake: تگرف tavrix_user + وابستگی images.

## 0.7 — 2026-11-30

- **userland فایل‌محور** (ادامه‌ی Ring 3):
  - SYS_OPEN/SYS_READ/SYS_CLOSE (اعداد 4/5/6) و SYS_WRITE با fd:
    fd=1 کنسول، fd≥3 فایل.
  - fd table با مالکیت tid؛ حالت خواندن = کل فایل در open + cursor؛
    حالت نوشتن = append و flush با tfsd_put در close.
  - رجیستری خروج پ-نام (syscall_exit_code_of / exit_seen_of) برای
    اثبات در تست‌ها — race «آخرین خروجی» بین hello و fsdemo حذف شد.
  - آرشیو کاربر TVRA v2 در بایت 48MiB: سرآیند + دایرکتوری
    (name/size/entry VA/offset) + payload ها؛ دو برنامه: hello و
    fsdemo، هر کدام اسلات VA و پشته‌ی user خودشان.
  - user/user.ld.tmpl با @BASE@ — بیلد (bash و CMake) پ-برنامه
    اسکریپت لینکر می‌سازد.
  - فیکس‌ها: BUG-013 (sizeof ساختار دایرکتوری 40 به‌جای 36 →
    packed)، تست 21 (race)، tfsd_stat با NULL out ها false
    برمی‌گرداند (تست با مقدار واقعی صدا زده شد).
  - تست ۲۲: «userfs: ring-3 open/read/write/close over TFSD» —
    fsdemo.txt بعد از reboot روی دیسد می‌ماند.
- qmp_disk_test: انتظار پایداری حالا نسبی است (boot2 > boot1) چون
  خط store قبل از تست‌ها چاپ می‌شود.

## 0.8 — 2026-11-30

- **شل ring-3** (برنامه‌ی سوم آرشیو):
  - stdin خط‌محور: syscall_stdin_push از ترمینال کرنل، SYS_READ(0)
    بلاک‌شونده داخل gate (thread_sleep_ms در همان پشته‌ی کرنلی)،
    echo ترمینالی، backspace.
  - فرمان `sh` در ترمینال کرنل: تحویل کیبورد به ring 3 با
    uload_spawn("sh")؛ خروج شل کیبورد را خودکار پس می‌دهد.
  - دستورهای sh: help/echo/write/cat/uptime/probe — همه با
    syscall فایل از CPL 3.
  - تست ۲۳: تزریق خط probe از سمت کرنل → خروج 77 → پس‌گرفتن
    کیبورد. روی ۴ هسته هم پاس شد.
- **فیکس‌ها**:
  - BUG-014: PHDRS با ALIGN(0x1000) سکشن .bss (NOBITS — در باینری
    تخت نیست) را به صفحه‌ی دوم می‌برد؛ uload از روی اندازه‌ی باینری
    صفحه می‌شمارد → .bss نگاشت‌نشده → #PF. حالا PHDRS بدون شکاف صفحه.
  - BUG-015: race SMP در تحویل stdin — volatile کافی نبود؛
    spinlock اتمیک با ACQUIRE/RELEASE.
  - هشدار RWX لینکر برای برنامه‌های کاربر حذف شد (PHDRS text RX /
    data RW). هشدار مشابه برای خود tavrix.elf باقی است: کرنل با
    باینری تختِ تک-سگمنت لود می‌شود و شکاف سگمنت مستلزم لودر
    multi-segment در stage2 است (سند شده، دردسر کم-ریسک فعلا).

## 0.9 — 2026-11-30

- **فرایند با فضای آدرس اختصاصی + fork/waitpid**:
  - page_new_pml4_user: ریشه‌ی خصوصی برای هر برنامه‌ی ring-3
    (کپی کامل نیمه‌ی کِرنل + بازسازی نیمه‌ی پایین بدون نشت کاربر).
  - scheduler: sched_switch_as — یک CR3-switch در هر تعویض task.
  - SYS_GETPID(7)/SYS_FORK(8)/SYS_WAITPID(9)؛ فرزند = TCB تازه با
    فریم کامل والد (user_iret_full_trampoline در context.asm) و
    کپی تک‌تک صفحات کاربر از طریق پنجره‌ی PAGE_COPY_VA.
  - user/forkdemo.c: اثبات ایزولاسیون از CPL 3 — فرزند حافظه‌ی
    خودش را بازنویسی و با 42 خارج می‌شود؛ پدر waitpid(42) می‌گیرد
    و دست‌نخوردگی حافظه‌ی خودش را تأیید می‌کند.
  - تست ۲۴: برچسب pid تازه + دو root متمایز + کدهای خروج.
- **فیکس‌ها** (BUGS.fa.md):
  - BUG-016: پنجره‌ی کپی داخل پنجره‌ی heap بود (PML4[384]).
  - BUG-017: root خصوصی ناحیه‌ی per-CPU (PML4[16]) را نداشت.
  - BUG-018: root خصوصی MMIO پایین (VGA/LAPIC) را نداشت → فریز.
  - BUG-019: ترفند rent اسکرچ (PML4[385]) روی سخت‌افزار
    غیرقابل‌اعتماد بود → page_map_into با رقص CR3 بازنویسی شد.
  - BUG-020: درایور ATA قفل SMP نداشت + uload هر بار آرشیو را از
    دیسک می‌خواند → شکست spawn روی ۴ هسته.

## 0.10 — 2026-11-30

- **جدول fd پ-پروسس + وراثت fork**:
  - ufile_t × 16 داخل process_t؛ دروازه‌ی syscall از جدول مالک
    استفاده می‌کند (OPEN/READ/WRITE/CLOSE).
  - SYS_FORK: process_dup_files — کپی خصوصی جدول + deep-copy
    بافرها؛ خروج فرایند: process_close_files (flush به TFSD).
  - user/fddemo.c (برنامه‌ی پنجم، slot 0x10400000): فرزند با fd
    ارثی می‌نویسد، child.txt خودش را باز/بسته می‌کند، exit 42؛
    پدر بعد از waitpid با همان fd می‌نویسد (اثبات بقا) و محتوای
    child.txt را بازخوانی می‌کند.
  - تست ۲۵: کدهای خروج + بررسی سمت کرنل که TFSD واقعاً
    FROM-CHILD را نگه داشته.
- BUG-021 در BUGS.fa.md.

## 0.10.1 — 2026-11-30 (hotfix پنیک 3-هسته‌ای کاربر)

- BUG-022: بخش بحرانی وقفه‌خاموش در حلقه‌ی کپی fork و page_map_into.
- BUG-023: قفل سراسری FS روی همه‌ی API های tfsd.
- BUG-024: قفل پنجره‌ی کپی + PML4_SCRATCH (بخش بحرانی ساخت ریشه).
- BUG-025: قفل PMM (رفع double-alloc).
- BUG-026: رفع orphan شدن تسک‌های pinned در pin-stash زمان‌بان.
- وضعیت: 1cpu پایدار 25/25؛ 2cpu سبز؛ 3/4cpu هنوز ناپایدار (مستند در BUGS).

## 0.10.2 — 2026-11-30 (ریشه‌یابی پنیک rip=0x3 در گزارش‌های 2/3 هسته‌ای)

- BUG-028: rq_pick_for مشترک (چک cpu_pin) برای schedule و schedule_dead -
  ریشه‌ی پنیک هر دو گزارش کاربر.
- BUG-027: قفل جدول پروسه (next_pid/list) و رجیستری خروج.

## 0.10.3 — 2026-11-30
- BUG-029: خواب اتمی زیر rq_lock (sched_sleep_blocked) + بستن sched_add
  نسبت به THREAD_SWITCHING + dump پنیک غنی (current-tcb، استک heap).
- وضعیت: تک‌هسته 25/25؛ SMP: 2/6 ران کامل بدون پنیک، بقیه هنگ/پنیک با
  امضای جدید BUG-030 (باز).

## 0.10.4 — 2026-11-30 (BUG-030 بسته شد؛ SMP سبز کامل)
- GDT/TSS per-CPU: gdt_init_cpu + gdt_set_kernel_stack هدف‌گیری per-core +
  لود در ap_main + حلقه‌ی بی‌بازگشت sched_ap_enter.
- رگرسیون: 1cpu=25/25، 2cpu×2=24/0، 3cpu×2=24/0، 4cpu=24/0 — صفر پنیک.
  (24 روی SMP: تست fair-share به‌درستی SKIP می‌شود.)

## 0.10.5 — 2026-11-30 (موازی‌سازی واقعی SMP اثبات شد)
- تست جدید «smp parallel distribution»: چهار نخ spinner + پنجره‌ی اندازه‌گیری؛
  الزام: سرویس 4/4 + کار واقعی روی ≥2 هسته در SMP (≥1 در تک‌هسته).
- حسابداری busy-ticks per-CPU (g_busy_ticks + sched_busy_ticks) و خط
  [diag] busy ticks در خروجی تست.
- join زودهنگام AP: kick صریح بعد از sched_start + کاهش حلقه‌ی diagnostic
  AP از 2M به 100k (عامل تاخیر join در TCG).
- sched_ap_enter: حلقه‌ی بی‌بازگشت با پارک hlt — بدون اسپم «joined».
- رگرسیون: 1cpu=26/0، 2cpu=25/0 (c0=478 c1=477)، 3cpu=25/0 (630/584/563)،
  4cpu=25/0 (533/566/540/564) — صفر پنیک، توزیع تقریباً مساوی.

## 0.11.0 — 2026-11-30 (Gem v1 — محیط گرافیکی)
- video/: درایور bochs dispi مستقیم از کرنل (0x1CE/0x1CF)، ست مود
  1024x768x32، نگاشت LFB در PML4[401] + canvas پیکسلی (rect/frame/text
  با فونت 8x16 موجود).
- gem/: دسکتاپ گرافیکی — wallpaper گرادیان + نوار بالا، پنجره welcome با
  مقادیر زنده سیستم (cpu/memory/ipc/crypto/tests)، پنجره notes، taskbar
  با ساعت RTC و uptime، نشانگر ماوس PS/2 واقعی (snapshot/restore).
- نخ refresh: به‌روزرسانی ثانیه‌ای ساعت/uptime/آمار SMP زنده.
- تست جدید phase-1: «gem video: dispi probe + mode + pixel».
- kernel: دو-مسیره — اگر dispi بود Gem صاحب صفحه می‌شود (لاگ‌ها فقط
  سریال)، وگرنه دسکتاپ متنی قبلی؛ ESC برگشت به دسکتاپ متنی.
- BUG-031: فیکس حلقه بی‌نهایت time_read_rtc (محدودسازی UIP + retries).
- رگرسیون: 1cpu=27/0، 2cpu=26/0، 3cpu=26/0 — صفر پنیک، دسکتاپ آنلاین در
  همه، فلش ماوس روی صفحه (56 پیکسل سفید تایید شد).
- شناخته: دکمه‌های taskbar هنوز static هستند؛ مسیر کلیک در گام بعد.

## 0.12.0 — 2026-12-01 (Gem v2 — تعاملی)
- فیکس لینک CMake (BUG-032): video.c و gem.c به KERNEL_SOURCES اضافه شدند.
- سیستم پنجره: سه پنجره (Shell/Tests/About) با z-order و X قابل کلیک؛
  باز/بسته شدن با بازکش کامل دسکتاپ.
- کلیک ماوس: لبه‌ی فشردن دکمه چپ در ISR فقط ثبت می‌شود؛ مسیریابی کلیک
  (دکمه‌های taskbar + دکمه X پنجره‌ها) در نخ Gem انجام می‌شود.
- شل داخلی Gem: صف کلید SPSC (نخ main تولید می‌کند، نخ Gem مصرف)؛
  دستورات help/uptime/verdict/mem/theme/clear/exit؛ خط ورودی با
  backspace.
- میان‌برهای کیبورد: s شل، t تست‌ها، a درباره، g چرخش تم wallpaper
  (سه تم: navy/teal، بنفش شب، جنگلی).
- تست تعاملی E2E از VNC/sendkey: پنجره‌ها باز/بسته شدند و سه دستور شل
  با خروجی واقعی روی صفحه رندر شد (اسکرین‌شات‌ها).
- محدودیت سندباکس: تزریق رویداد pointer از QMP/VNC در این QEMU 10 به
  PS/2 مهمان نمی‌رسد (packets=0)؛ مسیر کلیک از طریق همان منطق مشترک
  shortcut ها پوشش داده شد — روی ماشین کاربر با ماوس واقعی مسیر
  reporting 0xF4 فعال است.
- رگرسیون: 1cpu=27/0، 2cpu=26/0، 3cpu=26/0 — صفر پنیک.

## 0.12.1 — 2026-12-01 (BUG-033 — ردِ پوینتر روی دسکتاپ)

- گزارش کاربر (اسکرین‌شات): ده‌ها فلش ماوس روی کل دسکتاپ باقی مانده بود —
  ردِ مسیر پوینتر دائمی روی صفحه می‌ماند.
- ریشه‌ها و فیکس در docs/BUGS.fa.md (BUG-033): erase در «مکان ترسیم» به‌جای
  مختصات زنده، حذف paint تودرتو، snapshot واحد مختصات داخل paint، و clamp
  علامت‌دار در IRQ (اصلاح پرش پوینتر به لبه‌ی مقابل در حرکت چپ/بالا).
- سلف‌تست دو فازی درون‌کرنلی پیش از ثبت listener: trail (۹ موقعیت شامل
  لبه‌های بریده) + movement (۱۰ waypoint با پکت‌های PS/2 شبیه‌سازی‌شده و
  بازکشیدن به ازای هر پکت، با overshoot لبه‌ها). شکست هر فاز ⇒ gem_start
  false ⇒ بازگشت به دسکتاپ متنی.
- نخ Gem حالا با گام ۲۵ms پویش می‌کند (پوینتر روان‌تر؛ بازکشیدن موس مستقل
  از تیک ثانیه).
- E2E زنده (scripts/gem_trail_test.py): دو اسکرین‌شات با فاصله‌ی ۴ ثانیه —
  دقیقاً یک فلش در مرکز و صفر پیکسل stale بیرون از سه ناحیه‌ی متنی زنده؛
  میان‌برهای t/g از send-key تایید شدند. اسکرین‌شات‌ها در download/.
- پنجره‌ی Gem notes حالا «BUG-033 closed: pointer trail gone» را نشان می‌دهد.
- شناخته: تزریق pointer از QMP/VNC در این سندباکس به PS/2 مهمان نمی‌رسد
  (مستند در 0.12.0) — مسیر حرکت با سلف‌تست درون‌کرنلی قطعی پوشش داده شد.
- رگرسیون: 1cpu=27/0، 2cpu=26/0، 3cpu=26/0 — صفر پنیک؛ کرنل 138240 بایت.

## 0.12.2 — 2026-12-01 (BUG-034 — ماوس روان + درگ پنجره‌ها)

- BUG-034 فیکس شد: نرخ نمونه‌برداری PS/2 از پیش‌فرض ۱۰Hz به ۲۰۰Hz (0xF3)
  — پوینتر دیگر گیر نمی‌کند، تا تمام صفحه پایین/راست می‌رود و کلیک‌های
  سریع بلعیده نمی‌شوند؛ جزئیات در docs/BUGS.fa.md.
- hotspot کلیک به نوک فلش (0,0) منتقل شد (قبلاً +6,+8 بود و کلیک را
  چند پیکسل جابه‌جا می‌زد).
- **درگ پنجره‌ها**: فشردن نوار عنوان (۳۰px بالای هر پنجره‌ی باز) شروعِ
  درگ است — gem_press هیت‌تست می‌کند، gem_drag_step با هر حرکت پوینتر
  پنجره را جابه‌جا و دسکتاپ را کامل بازکش می‌کند (z-order اثبات‌شده)، و
  رهایش دکمه از طریق بیت‌های زنده‌ی mouse_get_state پایان درگ است.
  پنجره‌ی درگ‌شده همیشه کامل داخل صفحه می‌ماند (زیر نوار بالا، بالای
  taskbar). دکمه‌ی X همچنان بستن است، نه درگ.
- سلف‌تست سوم درون‌کرنلی: drag selftest — کلیک taskbar از مسیر
  gem_press (تم عوض می‌شود)، grab نوار عنوان، حرکت مصنوعی پوینتر
  (+120,+80) و بازگشت پنجره؛ شکست ⇒ برگشت به دسکتاپ متنی.
- fix کوچک: سلف‌تست درگ حالا erase را بعد از repaint نهایی انجام می‌دهد
  و gem_start قبل از ریست مختصات cursor_erase می‌کند (شبح فلش بعد از
  سلف‌تست‌ها حذف شد — توسط E2E پیدا شد).
- متن welcome/notes به‌روز شد: «Drag windows by their title bar».
- رگرسیون: 1cpu=27/0، 2cpu=26/0، 3cpu=26/0 — صفر پنیک؛ کرنل 139392 بایت.
  E2E: یک فلش، صفر پیکسل stale، میان‌برها زنده.

## 0.12.3 — 2026-12-01 (BUG-035 — خون‌ریزی متن زنده روی پنجره‌ها)

- BUG-035 فیکس شد (از اسکرین‌شات واقعی کاربر پیدا شد): redraw per-second
  خط آمار welcome و خط وضعیت نوار بالا با چک win_over حالا وقتی پنجره‌ای
  روی ناحیه‌شان درگ شده، رسم را رد می‌کنند — دیگر متن زنده روی شل/تست/درباره
  نمی‌نشیند؛ جزئیات در docs/BUGS.fa.md.
- رگرسیون: 1cpu=27/0، 2cpu=26/0، 3cpu=26/0؛ E2E سبز (یک فلش، صفر stale).
  کرنل 139584 بایت.

## 0.13.0 — 2026-12-01 (الگوبرداری از پروتوتایپ‌های کاربر — power + z-order)

- **مدیریت توان** از power.zip اتخاذ و واقعی شد: ماژول kernel/power با
  `power_shutdown` (ACPI S5 از روی FACP parse + fallback PIIX4)،
  `power_reboot` (RESET_REG از FACP → 0xCF9 → 8042) و `power_halt`.
  acpi/acpi.c حالا FACP را هم از RSDT/XSDT بیرون می‌کشد (pm1a_cnt/evt +
  reset register با چک طول جدول). دستورهای جدید شل گم: `reboot`،
  `shutdown`، `poweroff`، `halt`. دستور «never return» اند.
- **MCE (vector 18)**: handler الگوبرداری‌شده از power_callback.c ثبت شد —
  forensics + halt تمیز؛ MCE ماسک می‌ماند تا firmware فعال کند.
- **z-order پنجره‌ها** از الگوی window_manager.c پکیج gui: هر پنجره z دارد،
  کلیک روی بدنه/عنوان raise می‌کند (topmost-at هیت‌تست)، X با occlusion
  صحیح، باز کردن از taskbar/کیبورد به بالا می‌آید، رسم با sort پایدار.
  سلف‌تست drag حالا raise را هم چک می‌کند: «window moved +120,+80,
  z raised, clicks routed».
- جزئیات کامل اتخاذ/رد شدن: docs/ADOPTION.fa.md.
- کرنل 142464 بایت؛ E2E power: ریبوت واقعی (بنر دوم) + خاموشی واقعی
  (خروج QEMU با ACPI S5).

- کشف E2E: FADT واقعی QEMU 10 بلوک‌های IO را ۱۶ بایت قبل از آفست‌های spec
  می‌نویسد و RESET_REG در rev-1 ندارد → facp_parse حالا fallback اسکن جفت
  (evt, evt+4) دارد (0x600/0x604 پیدا شد)؛ مسیر ریبوت از 0xCF9/8042، مسیر
  خاموشی از PM1a_CNT=0x604. گزارش کامل: docs/ADOPTION.fa.md.
- نتایج نهایی 0.13.0: E2E-POWER سبز (ریبوت واقعی + خروج واقعی QEMU)،
  E2E-TRAIL سبز (یک فلش، صفر stale)، رگرسیون 1/2/3 هسته سبز.

## 0.14.0 — 2026-12-01 (الگوبرداری دوم — other.zip: زیرسیستم HPET)

- **HPET**: acpi.c جدول HPET را می‌خواند (GAS در آفست ۴۰ — از دامپ واقعی
  فیکس شد)؛ درایور time/hpet با map با PCD در پنجره‌ی APIC، caps log و
  hpet_ns() یکنواخت. زیرسیستم جدیدِ زمان پرتفصیل.
- **time/pit**: خواندن زنده‌ی شمارنده ch0 بدون reprogram + pit_wait_ms با
  حساب reload درست (باگ uint32-wrap توسط خود سلف‌تست پیدا شد).
- سلف‌تست «timer hpet monotonic + api sanity» — جمع: ۲۸ پاس.
- کوئریک TCG مستند شد: port-spin گست، i8254 را منجمد می‌خواند (فقط گزارش).
- کرنل 144576 بایت.

## 0.15.0 — 2026-12-01 (نقشه‌ی راه: AHCI واقعی + رفع بیلد CMake)

- **رفع بیلد CMake**: سه فایل گم‌شده (kernel/power/power.c، time/hpet.c،
  time/pit.c) به KERNEL_SOURCES اضافه شد — خطاهای undefined reference به
  power/hpet/pit ریشه‌کن شد؛ هشدار RWX با ‎-Wl,--no-warn-rwx-segments در هر
  دو بیلد (مستقیم و CMake) خاموش شد و هر دو بیلد از صفر بازتأیید شدند.
- **AHCI واقعی** (الگوی ahci_driver.c پروتوتایپ، بازنویسی روی زیرساخت خودمان):
  probe کلاس 0106، خواندن BAR5 از config space با pci_conf_read جدید، map HBA
  با PCD، bring-up پورت (توقف موتورها، SUD، COMRESET، FRE)، IDENTIFY با FIS
  H2D از طریق اسلات صفر، مسیر DMA با PRDT برای READ/WRITE DMA EXT (تا ۸ سکتور
  در هر فرمان)، چانک‌بندی داخلی.
- **سلف‌تست متقاطع storage**: خواندن AHCI DMA باید با ATA PIO روی همان
  LBAها یکی باشد + راندترپ write/readback/restore در LBA8 — بدون دیسک AHCI
  = SKIP صادقانه.
- **یافته‌های QEMU ثبت‌شده در کد** (قابل استفاده برای هر درایور آینده):
  GHC بیت۳۱=AE و بیت۰=HR (ست‌کردن HR کل کنترلر را در ریست نگه می‌داشت)؛
  QEMU بیت‌های CMD را نسبت به spec جابه‌جا تعریف کرده (FIS_RX=bit4،
  FIS_ON=bit14، LIST_ON=bit15) — ماسک‌ها دوپلتفته شدند؛ چیدمان هدر فرمان:
  CFL در ۱۶ بیت پایین DWORD0 و PRDTL در بالا (برعکس‌نوشتن با BADCFL رد
  می‌شد)؛ بایت‌های FIS H2D: ‎[0]=0x27، C در bit7 بایت دوم، فرمان در [2]،
  device در [7]، شمارنده در [12] (با دامپ FIS خود SeaBIOS تأیید شد).
- کرنل ~150KB؛ جمع سلف‌تست‌ها: ۲۹ پاس.
