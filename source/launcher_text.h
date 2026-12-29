#ifndef LAUNCHER_TEXT_H
#define LAUNCHER_TEXT_H
/* launcher_text.h - the settings screen's texts (launcher.c), English and Turkish. Plain data: the
 * host test extras/scripts/launcher_test.c checks that every description fits its two lines. */

enum { R_START, R_MODULE, R_LANG, R_CONFIRM, R_SPEED, R_HQ, R_SHADOW, R_TOUCH, R_REAR, R_LOG, R_REPAIR, R_SCREEN, R_QUIT, R_N };

typedef struct {
    const char *label[R_N], *desc[R_N];
    const char *on, *off, *cross, *circle;
    const char *help; /* %s: the confirm button */
    const char *low; /* free MB, MB needed */
} lt_text;

static const lt_text texts[2] = {
    {
        { "Start the game", "Module", "Language", "Confirm button", "World map speed-up (L + R)", "High quality textures",
          "Automatic character shadows", "Front touch screen", "Rear touch weapon switch",
          "Log file (log.txt)", "Repair at every start", "This screen at start", "Quit" },
        { "Saves the changes and starts the game.",
          "The module to play: Native, or a mod folder in ux0:data/warband/patch/Modules/ that has a module.ini.",
          "The language of the game.",
          "The button that confirms in menus and travels on the world map, the other one goes back or waits. Battle stays the same (oxswap).",
          "Hold L + R on the world map while time is running: it runs this many times faster (mapspeed.txt).",
          "Sharper equipment, trees, grass and sky. Uses about 7 MB more memory: large towns can get slower in long sessions.",
          "Character shadows switch on by themselves in small battles on open ground. Off: never (noshadowauto).",
          "Touch in menus, dialogues, the inventory and on the world map. Off: the front screen ignores touch.",
          "For L2/R2 grips: in battle the rear panel's upper left picks the next shield, its upper right the next weapon (reartouch).",
          "A small log.txt for bug reports. Off: no log (log_off).",
          "Every start checks the converted game files and rebuilds broken ones. Turn it off after the repair (install_repair).",
          "Off: the game starts at once. Hold L or R while the game starts to see this screen again (nolauncher).",
          "Saves the changes and closes the game." },
        "On", "Off", "Cross", "Circle", "Up/Down: choose     Left/Right or %s: change     Start: start the game",
        "Only %u MB are free on the memory card. The first start of this module needs up to %u MB, the game can crash "
        "without them.",
    },
    {
        { "Oyunu başlat", "Modül", "Dil", "Onay tuşu", "Dünya haritasında hızlandırma (L + R)", "Yüksek kalite dokular",
          "Otomatik karakter gölgeleri", "Ön dokunmatik ekran", "Arka dokunmatikle silah değiştirme",
          "Kayıt dosyası (log.txt)", "Her açılışta onarım", "Açılışta bu ekran", "Çıkış" },
        { "Değişiklikleri kaydeder ve oyunu başlatır.",
          "Native ya da ux0:data/warband/patch/Modules/ içinde module.ini dosyası olan bir mod.",
          "Oyunun dili.",
          "Menülerde onaylayan, haritada yola çıkaran tuş. Diğeri geri döner, haritada bekletir. Savaşta tuşlar değişmez (oxswap).",
          "Dünya haritasında zaman akarken L + R'yi basılı tutun: zaman bu kadar kat hızlı akar (mapspeed.txt).",
          "Teçhizat, ağaç, çimen ve gökyüzü daha net olur. Yaklaşık 7 MB ek bellek kullanır, uzun oturumlarda büyük şehirler yavaşlayabilir.",
          "Açık arazideki küçük savaşlarda karakter gölgeleri kendiliğinden açılır. Kapalı: hiç açılmaz (noshadowauto).",
          "Menülerde, konuşmalarda, envanterde ve dünya haritasında dokunma. Kapalı: ön ekran dokunmaya tepki vermez.",
          "L2/R2 kılıfları için: savaşta arka panelin sol üstü sonraki kalkanı, sağ üstü sonraki silahı seçer (reartouch).",
          "Hata bildirimi için küçük bir log.txt. Kapalı: log tutulmaz (log_off).",
          "Her açılışta dönüştürülmüş oyun dosyaları denetlenir, bozuklar yeniden oluşturulur. Onarımdan sonra kapatın (install_repair).",
          "Kapalı: oyun hemen başlar. Bu ekranı yeniden görmek için oyun açılırken L ya da R'yi basılı tutun (nolauncher).",
          "Değişiklikleri kaydeder ve oyunu kapatır." },
        "Açık", "Kapalı", "Çarpı", "Daire", "Yukarı/Aşağı: seç     Sol/Sağ ya da %s: değiştir     Start: oyunu başlat",
        "Hafıza kartında yalnız %u MB boş yer var. Bu modül ilk açılışta %u MB'a varan bir dosya oluşturur, yer kalmazsa "
        "oyun çökebilir.",
    },
};

#define LT_LANGS 4
static const char *const lang_name[LT_LANGS] = { "English", "Türkçe", "Chinese (Simplified)", "Chinese (Traditional)" };
static const char *const lt_code[LT_LANGS] = { "en", "tr", "cns", "cnt" };

#endif
