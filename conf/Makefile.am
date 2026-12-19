## Process this with automake to create Makefile.in

AUTOMAKE_OPTIONS = foreign

EXTRA_DIST = mcaster1.xml.in mcaster1_minimal.xml.in mcaster1_shoutcast_compat.xml.in mcaster1_auth.php \
             mcaster1.yaml.in mcaster1_minimal.yaml.in mcaster1_shoutcast_compat.yaml.in mcaster1_advanced.yaml.in
DISTCLEANFILES = mcaster1.xml.dist mcaster1_minimal.xml.dist mcaster1_shoutcast_compat.xml.dist \
                 mcaster1.yaml.dist mcaster1_minimal.yaml.dist mcaster1_shoutcast_compat.yaml.dist mcaster1_advanced.yaml.dist

docdir = $(datadir)/$(PACKAGE)/doc
doc_DATA = mcaster1.xml.dist mcaster1_minimal.xml.dist mcaster1_shoutcast_compat.xml.dist \
           mcaster1.yaml.dist mcaster1_minimal.yaml.dist mcaster1_shoutcast_compat.yaml.dist mcaster1_advanced.yaml.dist

install-data-hook:
	$(mkinstalldirs) $(DESTDIR)$(sysconfdir)
	$(mkinstalldirs) $(DESTDIR)$(localstatedir)/log/$(PACKAGE)
	test -f $(DESTDIR)$(sysconfdir)/mcaster1.xml || \
	$(INSTALL_DATA) mcaster1.xml.dist $(DESTDIR)$(sysconfdir)/mcaster1.xml
	test -f $(DESTDIR)$(sysconfdir)/mcaster1.yaml || \
	$(INSTALL_DATA) mcaster1.yaml.dist $(DESTDIR)$(sysconfdir)/mcaster1.yaml

uninstall-hook:
	-rm -f $(DESTDIR)$(sysconfdir)/mcaster1.xml $(DESTDIR)$(sysconfdir)/mcaster1.yaml

edit = sed -e 's,@pkgdatadir\@,$(pkgdatadir),g' \
	-e 's,@prefix\@,$(prefix),g' \
	-e 's,@sysconfdir\@,$(sysconfdir),g' \
	-e 's,@localstatedir\@,$(localstatedir),g' \
	-e 's,@PACKAGE\@,$(PACKAGE),g' \
	-e 's,@LOGDIR\@,$(localstatedir)/log/$(PACKAGE),g' \
	-e 's,@WEBROOT\@,$(pkgdatadir)/web,g' \
	-e 's,@ADMINROOT\@,$(pkgdatadir)/admin,g' \
	-e 's,@VERSION\@,$(VERSION),g'

mcaster1.xml.dist: $(srcdir)/mcaster1.xml.in Makefile
	$(edit) $(srcdir)/mcaster1.xml.in > mcaster1.xml.dist

mcaster1_minimal.xml.dist: $(srcdir)/mcaster1_minimal.xml.in Makefile
	$(edit) $(srcdir)/mcaster1_minimal.xml.in > mcaster1_minimal.xml.dist

mcaster1_shoutcast_compat.xml.dist: $(srcdir)/mcaster1_shoutcast_compat.xml.in Makefile
	$(edit) $(srcdir)/mcaster1_shoutcast_compat.xml.in > mcaster1_shoutcast_compat.xml.dist

mcaster1.yaml.dist: $(srcdir)/mcaster1.yaml.in Makefile
	$(edit) $(srcdir)/mcaster1.yaml.in > mcaster1.yaml.dist

mcaster1_minimal.yaml.dist: $(srcdir)/mcaster1_minimal.yaml.in Makefile
	$(edit) $(srcdir)/mcaster1_minimal.yaml.in > mcaster1_minimal.yaml.dist

mcaster1_shoutcast_compat.yaml.dist: $(srcdir)/mcaster1_shoutcast_compat.yaml.in Makefile
	$(edit) $(srcdir)/mcaster1_shoutcast_compat.yaml.in > mcaster1_shoutcast_compat.yaml.dist

mcaster1_advanced.yaml.dist: $(srcdir)/mcaster1_advanced.yaml.in Makefile
	$(edit) $(srcdir)/mcaster1_advanced.yaml.in > mcaster1_advanced.yaml.dist

debug:
	$(MAKE) all CFLAGS="@DEBUG@"

profile:
	$(MAKE) all CFLAGS="@PROFILE@"

