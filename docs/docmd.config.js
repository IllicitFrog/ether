export default {
  title: "Ether",
  url: "https://illicitfrog.github.io/ether",
  src: ".",
  out: "dist",
  theme: {
    appearance: "system"
  },
  // No AI features: no assistant widget, no llms.txt bundle, no OKF graph.
  plugins: {
    ai: { enabled: false },
    llms: false,
    okf: false,
  },
  // Explicit order (otherwise pages sort alphabetically).
  navigation: [
    { title: "Welcome", path: "/" },
    { title: "Getting Started", path: "/getting-started/" },
    { title: "etherctl", path: "/ctl/" },
    {
      title: "Deploy",
      path: "/deploy/server/",
      children: [
        { title: "Server", path: "/deploy/server/" },
        { title: "Office suite", path: "/deploy/office/" },
      ],
    },
    { title: "Admin Guide", path: "/admin/" },
    { title: "Performance", path: "/performance/" },
    { title: "Recipes", path: "/recipes-import-export/" },
    {
      title: "Security",
      path: "/security/overview/",
      children: [
        { title: "Overview", path: "/security/overview/" },
        { title: "Threat Model", path: "/security/threat-model/" },
        { title: "ASVS Checklist", path: "/security/asvs-checklist/" },
      ],
    },
    { title: "Architecture", path: "/architecture/" },
  ],
};
