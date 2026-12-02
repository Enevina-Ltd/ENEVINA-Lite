# Enevina Lite — valmistajan Wi-Fi-moduulin paikallinen ohjaus

Yksi Lite ohjaa yhtä lämpöpumppua kotiverkon kautta. Kuusi alla olevaa
Wi-Fi-liitäntää käyttävät yhteensopivaa pumpun omaa moduulia. Mitsubishi Electricin
CN105 + ESPHome on erillinen lisäosavaihtoehto. Tarkista sisäyksikkö, moduuli,
firmware ja paikallisen rajapinnan vastaus.

| Liitäntä ja malliesimerkki | Moduulin tunniste ja mittaukset | Ohjaustoiminnot | Liten näyttö |
| --- | --- | --- | --- |
| Midea/OEM V2/V3 `0xAC`, Frezzer Nordic V3 | Numeerinen laitetunnus, C0/BB-pohjaiset sisä- ja ulkolämpötilat kun laite välittää ne | HEAT/OFF ja malliprofiilin hyväksymät pyynnöt | Julkinen C0-vastaustallenne, V2/V3-kuljetusvektorit ja simuloitu vaihto. Frezzer V3: aiempi fyysinen luku ja asetusarvokoe. [msmart-ng](https://github.com/mill1000/midea-msmart) · [mallit](MIDEA_MODEL_CATALOG.md) · [kenttäkoe](../field/MIDEA_LAN_CONTROL_20261121.md) |
| Gree/EWPE Smart V1/V2 | Moduulin MAC. `TemSen` on valinnainen. | HEAT/OFF ja Celsius-pyynti kun laitteen tila ja mallirajat sallivat | AES-ECB/GCM-tilavasteet ja simuloitu vaihto. [Gree-lähde](https://github.com/tomikaa87/gree-remote) · [Lite](GREE_LAN.md) |
| Daikin legacy HTTP, BRP069B41-esimerkkivaste | Moduulin MAC, `htemp` / `otemp` | HEAT/OFF ja mallin Celsius-pyynti | HTTP-vastausvektori ja simuloitu vaihto. [pydaikin](https://github.com/fredrike/pydaikin/blob/master/pydaikin/daikin_brp069.py) · [Lite](DAIKIN_LEGACY.md) |
| Daikin DSIoT, FTXM71/BRP084-esimerkkivaste | Moduulin MAC ja tilalukeman mahdolliset lämpötilat. Moduulin vasteen ikä ja anturin mittausaika ovat erillisiä. | Tilanluku | DSIoT JSON -vektori ja simuloitu vaihto. Liten mittausnäkymä merkitsee mittausajan vahvistamattomaksi. [BRP084-referenssi](https://community.hubitat.com/t/release-daikin-brp084-local-controller/165047) · [Lite](DAIKIN_DSIOT.md) |
| Mitsubishi Heavy Industries WF-RAC, HTTP 51443 | Moduulin MAC ja tilaosan sisä-/ulkolämpötilat | HEAT/OFF ja hyväksytty mallikohtainen asetusarvo paikallisella operaattoritunnisteella | Tarkistussummalliset binäärivektorit ja simuloitu vaihto. [WF-RAC-referenssi](https://github.com/blues-sechseck/Mitsubishi-WF-RAC-Integration) · [Lite](MHI_WF_RAC.md) |
| ECHONET Lite, sisäyksikkö `0x0130` | Solmun EPC `0x83` ja sisäyksikön instanssi. Huone EPC `0xBB`, ulko `0xBE`, asetusarvo `0xB3`. | Ominaisuuskartta ja hyväksytyt mallirajat määräävät komennot. | UDP-kehykset, ominaisuuskartat ja simuloitu vaihto. [ECHONET-määrittely](https://echonet.jp/wp/wp-content/uploads/pdf/General/Standard/Release/Release_Q/Appendix_Release_Q_E.pdf) · [Lite](ECHONET_LITE.md) |
| Mitsubishi Electric MSZ-FD25VA ja erillinen CN105/ESPHome-silta | Lähiverkon sillan MAC ja tuettu climate-entiteetti. Huonelämpö vaatii erillisen pumpulta varmennetun näytteen. | HEAT/OFF ja sillan hyväksytty pyynti. | Simuloitu vaihto. Aiempi fyysinen näyttö koskee MSZ-FD25VA-pilottia. [ESPHome](https://esphome.io/components/climate/mitsubishi_cn105/) · [Lähdenäyttö](../field/CN105_SOURCE_PROOF_20261117.md) |

Vaihtokokeessa käytettiin tuotantokoodekkeja ja simuloituja vastaajia.
Uuden vaihtopolun fyysinen validointi ja NVS:n sähkökatkokoe kuuluvat
laitekohtaiseen hyväksyntään. Mallinimi tai sovelluksen nimi ei yksin vahvista
yhteensopivuutta. Gree V1/V2 tarkoittaa tässä paikallisen salauksen
sukupolvia. WF-RAC:n HTTPS-versiot ja Mitsubishi Electric MELCloud käyttävät
eri rajapintoja.

## Mitä "pilvetön" tarkoittaa

- **L0**: sekä käyttöönotto (WLAN-liitos, tunnisteet/avaimet) että myöhempi ohjaus voidaan tehdä ilman valmistajan pilveä. Näytä L0 vain, jos **molemmat** vaiheet on dokumentoitu/todennettu.
- **L1**: laitetta voidaan *ohjata paikallisesti ilman internetiä*, mutta ensiliitos, token/key, sertifikaatti tai sovelluksen laiteparitus voi vaatia internetin/pilven. **Ei vastaa vaatimusta "ilman pilveä" alusta loppuun.**
- **L?**: paikallinen protokolla on julkaistu, mutta pilvetön käyttöönotto tai avainten elinkaari ei ole varmistettu.
- **Midean näyttö:** natiivi `0xAC` V2/V3 -luku ja manuaaliohjaus on toteutettu. Frezzer Nordic V3 läpäisi OFF / HEAT 22 -> 23 -> 22 C -kokeen erillisillä lukuvahvistuksilla; [tulos](../field/MIDEA_LAN_CONTROL_20261121.md). [Malliluettelo](MIDEA_MODEL_CATALOG.md) erottaa tämän fyysisen kokeen lähdeprojektien malliraporteista ja OEM-ehdokkaista. Muiden protokollien Lite-toteutusten tila näkyy yllä olevassa taulukossa.

Tärkeää: yhden valmistajan tunnus, OEM-merkki, sovelluksen nimi tai Wi-Fi-mainos **ei** riitä mallin hyväksymiseen. Ratkaisevia ovat Wi-Fi-sovitin, sen laiteohjelmisto, paikallisen protokollan versio ja todellinen read-only-yhteys.

## Valmistajamoduulien aiempi lähdevertailu

| Perhe / mahdollisia merkkejä | Alkuperäinen Wi-Fi / tunnistin | Paikallinen liikenne | Pilvettömyys | Valmistajan/OEM:n mallinäyttö tai rajoitus | Lähdekoodi / ohje |
| --- | --- | --- | --- | --- | --- |
| **Midea LAN**; Frezzer Nordic sekä lähteiden Midea/OEM-mallit | Löydetty **0xAC**-laite, tuore tilaluku ja laitteen todelliset ohjausominaisuudet | UDP 6445/20086 löytö, TCP **6444**; Liten toteutus **V2 ja V3**, ei V1 | **V2: L?** ensiliitoksen osalta; **V3: L1** aiemmin hankituilla token/key-tunnuksilla | Frezzer Nordic V3:n asetusarvokoe tehty. Muut nimet ja ominaisuusrajat: [12 malliriviä ja OEM-lähteet](MIDEA_MODEL_CATALOG.md). CC ja vesikiertoiset perheet ovat eri koodekkeja | [msmart-ng](https://github.com/mill1000/midea-msmart), [Midea Smart AC](https://github.com/mill1000/midea-ac-py), [midea-local](https://github.com/midea-lan/midea-local) |
| **Gree / EWPE**; Gree, Daitsu, Sinclair, Cooper&Hunter, EcoAir, ProKlima, Toyotomi/Tosot-osajoukko | **EWPE Smart / GREE+** -yhteensopiva Wi-Fi-ohjain; oikea moduuli, ei vain brändi | UDP **7000**; AES-ECB ja uudempien versioiden AES-GCM | **L0 mahdollinen**: julkaistu paikallinen WLAN- ja laiteavaimen bind ilman pilvitiliä, varmennettava moduulikohtaisesti | Referenssi **Toyotomi Umi UTN/UTG-12CH**; muiden mallien tarkat tuet varmennettava | [gree-ac](https://github.com/georgevgs/gree-ac), [EWPE Smart HA](https://github.com/anaryk/ewpe-smart-ha), [Gree Climate](https://github.com/RobHofmann/HomeAssistant-GreeClimateComponent) |
| **Daikin Local**; vain paikallis-API:ta tarjoavat Wi-Fi-sovittimet | BRP069Axx/Bxx (esim. B41/B45), BRP072A42/A43; osa BRP069C4x/BRP084Cxx firmware-versioista | Valmistajan HTTP REST / uudempi JSON API; discovery UDP 30050 / 30000 | **L?**: paikallinen käyttö todettu joillakin, moduuli/firmware ja käyttöönotto tarkastettava | HA:ssa vahvistettu **FTXM25QVMA, FTXM20YVMA, FTXM60WVMA, FTXS09LVJU / 15LVJU / 18LVJU, FVXS15NVJU** oikeilla sovittimilla. **C4x/C8x ja v2.8.x/3.x erityinen epävarmuus** — älä yleistä | [HA Daikin](https://www.home-assistant.io/integrations/daikin/), [pydaikin](https://pypi.org/project/pydaikin/), [BRP069C4x reverse engineering](https://github.com/daimik/Daikin-BRP069C4x-Local-API) |
| **Mitsubishi Heavy Industries WF-RAC** (ei Mitsubishi Electric/MELCloud) | WF-RAC / WF-RAC-HTTPS / WCBN4612L; Smart M-Air | Paikallinen HTTP(S) **51443**, mDNS `_beaver._tcp` mahdollinen | **L?**: käyttö ilman pilveä vahvistettu, alku-WLAN-paritus tarkastettava | **SRK20ZS-WF + SRK35ZS-WF / SCM45ZS-W** raportoitu toimivaksi | [WF-RAC HA](https://github.com/blues-sechseck/Mitsubishi-WF-RAC-Integration), [AirLAN](https://github.com/erdtsieck/airlan), [KazeMBridge](https://github.com/LabyDev/KazeMBridge) |
| **Haier SmartAir2, vanha sukupolvi**; tietyt Haier, Candy, Hoover, Thermor/Atlantic/Sauter Nagano -OEM:t | **KZW-W002 / MK-QTWIFI-03**, SmartAir2 | Paikallinen TCP **56800**; Wi-Fi-SoftAP **192.168.0.1:56797** | **L0** kyseisen moduulin tuetulla firmwarella: paikallinen moduulin Wi-Fi-paritus dokumentoitu | **Haier HSU-09HNH103/R2**, moduuli 0011800292M, firmwares G_1.0.00/e_1.2.03 raportoitu; SoftAP-testattu FW 2.18 toisessa projektissa | [Haier local HA](https://github.com/ddnlv/haier-kzw-w002-local), [Haier Wi-Fi pairing tool](https://github.com/BaptGosse/haier-kzw-w002-wifi-tool) |
| **Hisense Ayla / osa Fujitsu FGLair** | **AEH-W4B1 / AEH-W4E1**, Ayla LAN | Paikalliset LAN-callbackit, salatut viestit; Liten täsmällinen porttikartta selvitettävä | **L1** pilviavainhaulla, **L?** jos avain hankitaan muuta kautta; manuaalinen LAN-avain voidaan antaa | **AEH-W4A1** käyttää mahdollisesti muuta protokollaa. **ConnectLife** ei kuulu tämän ajurin tuen piiriin | [Hisense Ayla HA](https://github.com/szupi-ipuzs/hassio-hacs-hisense-aircon) |
| **AUX BroadLink WLAN** | BroadLink DNA -Wi-Fi, laitetunniste **0x4e2a** | Paikallinen UDP **80**, AES-128-CBC | **L?**: koodi toimii ilman valmistajan pilveä; pilvetön paritus varmennettava | AUX-split esimerkit, MAC-alku **24:df:a7** testissä; ei kattava mallilista | [AUX LAN](https://github.com/renzo-ezagui/homelab-ha-aux-lan), [Broadlink AC HA](https://github.com/Jav1x/broadlink-ac) |
| **Samsung SmartThings LocalThings** | Tuettu SmartThings-yhteensopiva sisäinen LAN-laiteohjelmisto | LAN CoAP/DTLS (mallikohtaisesti), vanhemmat TCP 8888 | **L1/L?**: ensiasennus voi hakea julkisen tunnisteen Samsungilta; osa tarvitsee avaimen/sertifikaatin | Yksittäistä ilmalämpöpumppumallia ei vielä vahvistettu Enevinalle | [LocalThings](https://github.com/mbillow/localthings), [SmartThings-Local](https://github.com/QuiteYellow/SmartThings-Local) |

**Ei vielä paikallisesti todennettu Enevinaa varten:** LG ThinQ / Rethink-/Ponder-palvelinemulaatiot; Tuya-paikalliset avaimet; Panasonic MirAIe; Hisense ConnectLife; muut valmistajat ja listan ulkopuoliset OEM:t. Niitä ei merkitä tuetuiksi eikä suositella ilman uutta moduulikohtaista näyttöä. **Mitsubishi Electricin oma Wi-Fi/MELCloud ei ole sama kuin MHI WF-RAC eikä mökin CN105-silta.**

## Erityinen havainto: Daikin-lähteissä versioristiriita

Home Assistantin nykyinen [Daikin-ohje](https://www.home-assistant.io/integrations/daikin/) kertoo BRP084Cxx-firmware 2.8.0:n lisätystä tuesta. [pydaikin](https://pypi.org/project/pydaikin/) ja [BRP069C4x-tutkimus](https://github.com/daimik/Daikin-BRP069C4x-Local-API) kuvaavat 2.8.x:n paikallisrajapintaa. Toisaalta [Homebridge-projekti](https://tasict.github.io/homebridge-daikin-local-platform/) raportoi osan uusista BRP069C4x/C8x-laitteista pilvirajoitteisiksi, ja [HA:n issue #44966](https://github.com/home-assistant/home-assistant.io/issues/44966) kyseenalaistaa joidenkin 2.8.0-firmwareversioiden saatavuuden. **Dokumentaatio ei todista, että käyttäjän tietty sovitin olisi yhteensopiva.** Kirjaa aina sovitin + firmware + luku-API-testin tulos.

## Enevina hyväksyntäportit

1. Tunnista **sisäyksikön tyyppikilpi, Wi-Fi-moduulin tarkka tunniste/firmware, valmistajan sovellus**, laitteen oma IP ja protokollaversio. Sovi yksi pumppu yhtä Liteä kohti.
2. Varmista **pilvetön ensikäyttöönotto** erillään siitä, että LAN-ohjaus toimii kerran ladatuilla avaimilla. Merkitse tarkasti L0/L1/L?.
3. Tee **vain luku**: paikallinen discovery, autentikointi, virraton tilakysely; tallenna aikaleimat, virhekoodit, tilatiedon lähde ja tuoreus. **Älä muuta asetusarvoja tai katkaise syöttöä.**
4. Katkaise **vain valmistajan internet-yhteys palomuurilla**, säilytä LAN-yhteys, ja varmista uusintakäynnistyksen, DHCP/IP-muutoksen ja usean tunnin seurannan aikana, että *uusi* mittaus saadaan ilman internetiä. Älä hukkaa pumppua internettestissä.
5. Porttaa ensin **C++/ESP-IDF read-only -adapteri**, lisää raakasanoman/parserin testivektorit, väärät avaimet/paketit ja palautumiskokeet. Sen jälkeen toteuta turvalliset kirjoituskomennot vain erikseen hyväksytyssä laitekohtaisessa testissä Supervisorin kautta.
6. Mallin hyväksyntä vasta todellisen laitteen kokeista: `discovered → authenticated → reads fresh → offline reauth → supervised command ACK → recovery`. Kirjaa puuttuvat ominaisuudet eikä oleta energiamittausta tai sulatusdataa.

**Turvallisuus/lisenssi:** Pelkkä GitHub-lähdekoodi ei tarkoita, että koodi on vapaasti kopioitavissa suljettuun kaupalliseen tuotteeseen. Tarkista jokaisen riippuvuuden lisenssi ja attribuutio erikseen; ensisijaisesti tee itsenäinen protokolla-adapteri, dokumentoi testivektorit. Ei tunnuksia, Wi-Fi-salasanoja, MAC-osoitteita tai token/key-arvoja GitHubiin. Älä päivitä pumppujen firmwarea tai parita niitä uudelleen ilman erillistä hyväksyntää.

Lisäohje: [yhdistäminen](LOCAL_WIFI_CONNECTION_GUIDE.md) · [kellarin Midea](MIDEA_CELLAR_PILOT.md).
