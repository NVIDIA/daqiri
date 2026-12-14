// Entries for the News & Publications page (docs/news.md), rendered by news.js.
//
// Fields: id, section (nvidia | partner | research | resources), title,
// date (ISO YYYY-MM-DD), summary, publisher, partner, type, url (http/https),
// optional links [{label, url}]. Add entries here; the page sorts by date.
// "resources" (white papers and reports) stays hidden until one entry exists.
window.DAQIRI_NEWS = {
  items: [
    {
      id: "PUB-0008",
      section: "nvidia",
      title: "Enabling Real-Time AI for Scientific Instruments with GPU-Native Data Acquisition",
      date: "2026-11-19",
      summary: "A Berkeley Lab electron microscopy camera illustrates how DAQIRI moves detector data into GPU processing during an experiment.",
      publisher: "NVIDIA",
      partner: "Lawrence Berkeley National Laboratory",
      type: "Technical blog",
      url: "https://developer.nvidia.com/blog/enabling-real-time-ai-for-scientific-instruments-with-gpu-native-data-acquisition/",
      links: []
    },
    {
      id: "PUB-0007",
      section: "nvidia",
      title: "NVIDIA CUDA-X Libraries Give Agents the Tools to Accelerate Scientific Discovery",
      date: "2026-11-16",
      summary: "A look at CUDA-X for science, including DAQIRI's role connecting an electron microscopy detector to GPU processing.",
      publisher: "NVIDIA",
      partner: "Lawrence Berkeley National Laboratory",
      type: "NVIDIA blog",
      url: "https://blogs.nvidia.com/blog/cuda-x-libraries-agents-accelerate-scientific-discovery/",
      links: []
    },
    {
      id: "PUB-0015",
      section: "partner",
      title: "SYNAPS-I: Intelligent Computing Transforms X-ray Imaging, from Data Collection to Discovery",
      date: "2026-11-04",
      summary: "Brookhaven describes a multi-laboratory effort to advance X-ray and neutron imaging with intelligent computing.",
      publisher: "Brookhaven National Laboratory",
      partner: "SYNAPS-I collaboration",
      type: "Partner article",
      url: "https://www.bnl.gov/newsroom/news.php?a=223173",
      links: []
    },
    {
      id: "PUB-0006",
      section: "nvidia",
      title: "Things That Go Beep in the Night: Agentic AI Joins the Search for Extraterrestrial Signals",
      date: "2026-10-30",
      summary: "Breakthrough Listen and the SETI Institute use accelerated streaming and AI at the Allen Telescope Array.",
      publisher: "NVIDIA",
      partner: "SETI Institute; Breakthrough Listen",
      type: "NVIDIA blog",
      url: "https://blogs.nvidia.com/blog/ai-joins-the-search-for-extraterrestrial-signals/",
      links: []
    },
    {
      id: "PUB-0005",
      section: "partner",
      title: "Bringing Intelligence Closer to the Data",
      date: "2026-10-06",
      summary: "NI explores how measurement hardware, DAQIRI and Holoscan can bring AI processing closer to instrument data.",
      publisher: "NI",
      partner: "NI",
      type: "Partner article",
      url: "https://www.ni.com/en/solutions/semiconductor/bringing-intelligence-closer-data.html",
      links: []
    },
    {
      id: "PUB-0002",
      section: "research",
      title: "A-GHOST: High-rate streaming of trigger-level data to programmable GPU inference",
      date: "2026-10-01",
      summary: "I. Xiotidis and coauthors describe a proof-of-concept backend using DAQIRI for high-rate streaming into GPU inference. Date shown is the arXiv submission date.",
      publisher: "arXiv",
      partner: "CERN / ATLAS",
      type: "Research paper",
      url: "https://arxiv.org/abs/2610.01761",
      links: []
    },
    {
      id: "PUB-0003",
      section: "nvidia",
      title: "Enable Real-Time AI for High-Speed Data Acquisition with NVIDIA DAQIRI",
      date: "2026-06-22",
      summary: "An introduction to DAQIRI and the A-GHOST project at CERN, with practical links for developers.",
      publisher: "NVIDIA",
      partner: "CERN / ATLAS",
      type: "Technical blog",
      url: "https://developer.nvidia.com/blog/enable-real-time-ai-for-high-speed-data-acquisition-with-daqiri/",
      links: []
    },
    {
      id: "PUB-0004",
      section: "nvidia",
      title: "From Materials Simulation to Experimental Astronomy, New NVIDIA AI Software Unlocks Scientific Discoveries",
      date: "2026-06-22",
      summary: "NVIDIA introduces software for AI in science, including the DAQIRI data-streaming library.",
      publisher: "NVIDIA",
      partner: "CERN / ATLAS",
      type: "NVIDIA blog",
      url: "https://blogs.nvidia.com/blog/ai-for-science-software-cuda/",
      links: []
    }
  ]
};
